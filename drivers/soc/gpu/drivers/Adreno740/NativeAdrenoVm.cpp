/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoVm.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoVmAlias.h"
#include "NativeAdrenoGlobalImportIndex.h"
#include "NativeAdrenoGpuContext.h"
#include <pexpert/pexpert.h>
extern "C" void proc_selfname(char *,int);
extern "C" volatile uint32_t native_adreno_trace_stage;
extern "C" {int (*native_adreno_dram_read32)(uint64_t,uint32_t *);int (*native_adreno_cached_read32)(uint64_t,uint32_t *);
    int (*native_adreno_line_audit)(uint64_t,size_t,uint32_t *,uint32_t *);}
#include <string.h>
#include <IOKit/IOLib.h>
/* 1 once the board proved the GPU's cacheable inner-shareable accesses coherent with the CPU's caches in both directions (the A740's
 * ADRENO_QUIRK_HAS_CACHED_COHERENT behind the dma-coherent GPU SMMU, which Linux maps with IOMMU_CACHE): a mapping with write-back
 * attributes then needs no CPU cache maintenance. 0 keeps every mapping maintained as before. Counters: maintenance passes skipped for
 * coherent mappings at map, unmap, submission and completion. */
extern "C" {volatile uint32_t native_adreno_io_coherent;volatile uint32_t native_adreno_coherent_skips[4];
volatile uint64_t native_adreno_manifest_stats[8];}
static bool coherentMapping(unsigned writeback) {return writeback && native_adreno_io_coherent;}
/* Only mappings actually backed by WB-IS SMMU PTEs under proven IO coherence skip CPU cache maintenance.
 * Non-coherent (writeback=0) RW imports must always maintain dc cvac/civac (fail-closed; never assume CPU untouched). */
/* Mappings of one cache/shareability/privilege class may share pages; only pages shared across classes refuse. */
static unsigned aliasClass(unsigned permissions,unsigned writeback,unsigned shareability)
{return writeback|(shareability<<1)|((permissions&ArmSmmu4KPrivileged)?8u:0u);}
static bool validBinding(const NativeAdrenoVmRegion &r,unsigned upper)
{
    return r.tables && r.arena && r.state && !r.tables->quarantined() && r.tables->provider() &&
        r.arena->pages==r.tables->provider() && r.arena->upper_region==upper &&
        r.tables->provider()->find(r.tables->provider()->cookie,r.arena->config.table_physical) &&
        r.state->prepared && !r.state->poisoned && !r.state->tables.leaf_pages;
}
ArmSmmu4KLiveRegion NativeAdrenoVm::region(unsigned upper,const ArmSmmu4KRange *ranges,size_t count) const
{
    return {regions_[upper].arena,regions_[upper].state,ranges,count};
}
/* Board hook and per-phase time of the two table transactions, for the log: [0] map, [1] unmap; each row is count, the phases in order, the slowest call
 * and the bytes mapped (int-134: BoMap averaged 135 ms and the desktop crawled). */
extern "C" {uint64_t (*native_adreno_vm_now_us)(void)=nullptr;volatile uint64_t native_adreno_vm_phase_us[2][8];}
/* {count, us, spans} per kind: 0 map of driver memory, 1 import map without the alias pass, 2 import map with it, 3 unmap dropping its
 * pages from the TLB one by one, 4 unmap invalidating the ASID. */
extern "C" {volatile uint64_t native_adreno_vm_kind_us[5][3];}
namespace {
struct PhaseClock {
    uint64_t last=native_adreno_vm_now_us?native_adreno_vm_now_us():0,began=last;
    void lap(unsigned row,unsigned slot) {
        if(!native_adreno_vm_now_us)return;
        const uint64_t now=native_adreno_vm_now_us();native_adreno_vm_phase_us[row][slot]+=now-last;last=now;
    }
    uint64_t elapsed() const {return native_adreno_vm_now_us?native_adreno_vm_now_us()-began:0;}
    void done(unsigned row,uint64_t bytes) {
        if(!native_adreno_vm_now_us)return;
        const uint64_t total=native_adreno_vm_now_us()-began;
        native_adreno_vm_phase_us[row][0]+=1;native_adreno_vm_phase_us[row][7]+=bytes;
        if(total>native_adreno_vm_phase_us[row][6])native_adreno_vm_phase_us[row][6]=total;
    }
};
}
/* Transient SMMU observe diagnostics for concurrent CP_SMMU_TABLE_UPDATE read races:
 * [0]=recoveries [1]=total_attempts [2]=max_attempts [3]=last_scr0 [4]=last_tcr
 * [5]=last_tcr2 [6]=last_sctlr [7]=last_cbar [8]=last_cba2r [9]=last_mair0
 * [10]=last_streams_verified [11]=last_phase_flags */
extern "C" {volatile uint32_t native_adreno_smmu_observe_diag[12];}
static ArmSmmu4KStatus observeStreamsChecked(const ArmSmmu4KIo *io,const ArmSmmu4KStreamState *s,
    const ArmSmmu4KContextConfig *c,ArmSmmu4KStreamResult *routes,bool all_streams)
{
    auto run=[&]() -> ArmSmmu4KStatus {
        return all_streams?ArmSmmu4KObserveStreams(io,s,c,routes):ArmSmmu4KObserveOwnedStreams(io,s,c,routes);
    };
    ArmSmmu4KStatus status=run();
    if(status!=ArmSmmu4KStateMismatch || !c || !c->ttbr0_switched)return status;
    /* With in-ring per-process TTBR0 switching (CP_SMMU_TABLE_UPDATE), the GPU CP can briefly
     * update CB0 TCR/SCTLR while another CPU thread runs observe*(). Re-observe across a bounded
     * ~200 us window before concluding SMMU state is genuinely corrupted and poisoning the VM. */
    const ArmSmmu4KStreamResult first=*routes;
    unsigned attempts=0;
    for(attempts=1;attempts<=64;++attempts) {
        IODelay(3);
        status=run();
        if(status!=ArmSmmu4KStateMismatch)break;
    }
    native_adreno_smmu_observe_diag[3]=first.scr0;
    native_adreno_smmu_observe_diag[4]=first.context.readback.tcr;
    native_adreno_smmu_observe_diag[5]=first.context.readback.tcr2;
    native_adreno_smmu_observe_diag[6]=first.context.readback.sctlr;
    native_adreno_smmu_observe_diag[7]=first.context.readback.cbar;
    native_adreno_smmu_observe_diag[8]=first.context.readback.cba2r;
    native_adreno_smmu_observe_diag[9]=first.context.readback.mair0;
    native_adreno_smmu_observe_diag[10]=first.streams_verified;
    native_adreno_smmu_observe_diag[11]=(first.context.phase&0xffu)|(all_streams?0x100u:0u)|
        (status==ArmSmmu4KSuccess?0x1000u:0u);
    if(status==ArmSmmu4KSuccess) {
        __atomic_add_fetch(&native_adreno_smmu_observe_diag[0],1u,__ATOMIC_RELAXED);
        __atomic_add_fetch(&native_adreno_smmu_observe_diag[1],attempts,__ATOMIC_RELAXED);
        uint32_t prev_max=__atomic_load_n(&native_adreno_smmu_observe_diag[2],__ATOMIC_RELAXED);
        while(attempts>prev_max && !__atomic_compare_exchange_n(&native_adreno_smmu_observe_diag[2],
            &prev_max,attempts,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
    return status;
}
ArmSmmu4KStatus NativeAdrenoVm::observe() const
{
    ArmSmmu4KStreamResult routes;
    ArmSmmu4KStatus status=observeStreamsChecked(&io_,streams_,context_,&routes,true);if(status)return status;
    ArmSmmu4KLiveRegion lower=region(0),upper=region(1);ArmSmmu4KLiveResult audit;
    status=ArmSmmu4KLiveAuditContext(context_,lower.arena?&lower:nullptr,upper.arena?&upper:nullptr,&audit);
    if(status)return status;
    return observeStreamsChecked(&io_,streams_,context_,&routes,true);
}
/* Global policy, the context image and the owned routes only. The scan of every other slot for a conflicting route read each
 * SMR/S2CR of the SMMU twice per map and unmap (int-152: 0.75 ms a pass, 1.3 s of the 3.2 s of 807 maps); observe(), which
 * observeCheap runs every 64 operations, keeps that scan. */
ArmSmmu4KStatus NativeAdrenoVm::observeStreamsOnly() const
{
    ArmSmmu4KStreamResult routes;
    return observeStreamsChecked(&io_,streams_,context_,&routes,false);
}
/* Every 64th table operation scans the SMMU's routes for a conflict with the owned ones; the ones between read no SMMU register
 * before the table transaction (int-159: a map read the owned routes before and after its transaction, 0.4 ms of its 1.7 ms). The
 * tables are not walked here: attach proved them whole and each transaction proves what it changes (i557u: a whole walk of both
 * regions every 64th operation stalled a map 37 ms). */
ArmSmmu4KStatus NativeAdrenoVm::observeCheap()
{
    if(++since_audit_>=64) {
        since_audit_=0;
        ArmSmmu4KStreamResult routes;
        ArmSmmu4KStatus status=observeStreamsChecked(&io_,streams_,context_,&routes,true);
        if(status==ArmSmmu4KFault && !fault_streams_) {
            /* A transient CB0 context fault from another process or hang recovery may still be latched until the
             * 500 ms hangcheck clears it. Clear any latched CB0 fault and re-observe once before poisoning this VM. */
            if(NativeAdrenoGpuContext *ctx=NativeAdrenoGpuContextObject()) {
                uint32_t fault[4]={};
                if(!ctx->endFault(fault) && fault[0]) {
                    IOLog("NativeAdrenoVm: observeCheap cleared transient CB0 fault asid=%u fsr=%#x far=%#x/%#x syn=%#x\n",
                          asid(),fault[0],fault[1],fault[2],fault[3]);
                    status=observeStreamsChecked(&io_,streams_,context_,&routes,true);
                }
            }
        }
        return status;
    }
    return ArmSmmu4KSuccess;
}
namespace {
struct VmOobScope {
    void (*release)(void *)=nullptr;
    void *cookie=nullptr;
    bool ok=true;
    VmOobScope(bool (*acq)(void *),void (*rel)(void *),void *ck,bool active=true)
    {
        if(active && acq && rel) {
            if(acq(ck)) {release=rel;cookie=ck;}
            else ok=false;
        }
    }
    ~VmOobScope() {if(release)release(cookie);}
    VmOobScope(const VmOobScope &)=delete;
    VmOobScope &operator=(const VmOobScope &)=delete;
};
}
IOReturn NativeAdrenoVm::fail(ArmSmmu4KStatus status,const char *site)
{
    poisoned_=true;result_.operation=status;result_.complete=false;
    char who[20]={};
    proc_selfname(who,sizeof who);
    uint32_t gfsr=0,fsr=0;
    {
        VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
        if(oob.ok) {
            if(io_.read32) {
                (void)io_.read32(io_.cookie,0x48,&gfsr);
                uint64_t cbOff=0;
                for(const auto &r:regions_)if(r.state && r.state->context_offset)cbOff=r.state->context_offset;
                if(cbOff)(void)io_.read32(io_.cookie,(size_t)cbOff+0x58,&fsr);
            }
        }
    }
    IOLog("NativeAdrenoVm: fail site=%s status=%u asid=%u proc=%.19s objs=%zu spans=%zu gfsr=%#x fsr=%#x fault_streams=%u\n",
          site?site:"?",unsigned(status),asid(),who,objects_,spanCount(),gfsr,fsr,fault_streams_?1u:0u);
    for(size_t i=0;mappings_ && i<high_;++i)if(mappings_[i].memory && !mappings_[i].shared)mappings_[i].memory->quarantine();
    for(auto &r:regions_)if(r.arena) {r.tables->quarantine();r.state->poisoned=1;}
    if(fault_streams_) {
        VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
        if(oob.ok) {
            ArmSmmu4KStreamResult routes;
            result_.quarantine=ArmSmmu4KFaultStreams(&io_,streams_,&routes);
        } else {
            result_.quarantine=ArmSmmu4KIoError;
        }
    }
    return kIOReturnIOError;
}
IOReturn NativeAdrenoVm::attach(const ArmSmmu4KIo *io,ArmSmmu4KContextConfig *context,
    ArmSmmu4KStreamState *streams,const NativeAdrenoVmRegion *lower,const NativeAdrenoVmRegion *upper,
    size_t capacity,unsigned budget)
{
    if(attached_ || changes_ || poisoned_)return kIOReturnBusy;
    if(!io || !context || !streams || (!lower && !upper) || !capacity ||
        !budget || budget>1048576 || (lower && !validBinding(*lower,0)) || (upper && !validBinding(*upper,1)))
        return kIOReturnBadArgument;
    const size_t first=capacity<1024?capacity:1024;
    changes_=IONewData(ArmSmmu4KRange,first);alias_scratch_=IONewData(uint32_t,first);mappings_=IONewData(Mapping,64);
    order_=IONewData(uint32_t,64);publish_slots_=IONewData(uint32_t,64);
    capacity_=first;mapping_capacity_=64;
    if(!changes_ || !alias_scratch_ || !mappings_ || !order_ || !publish_slots_ || !index_.allocate()) {freeTables();return kIOReturnNoMemory;}
    memset(mappings_,0,sizeof(Mapping)*64);
    free_hint_=0;high_=0;memset(class_spans_,0,sizeof(class_spans_));order_count_[0]=order_count_[1]=0;
    publish_count_=reassert_wc_count_=coherent_skip_count_=0;
    wc_dirty_recoveries_=0;
    imported_count_=imported_aliases_owned_=vm_maint_pins_=0;
    alias_degraded_=false;
    publish_io_coherent_=native_adreno_io_coherent;
    io_=*io;context_=context;streams_=streams;budget_=budget;
    if(lower)regions_[0]=*lower;if(upper)regions_[1]=*upper;
    for(unsigned i=0;i<2;++i)if(regions_[i].arena) {
        if(NativeAdrenoBindSmmuVisibility(regions_[i].tables,&visibility_[i])!=kIOReturnSuccess) {
            freeTables();regions_[0]={};regions_[1]={};return kIOReturnBadArgument;
        }
        regions_[i].arena->alias_scratch=alias_scratch_;regions_[i].arena->alias_scratch_entries=capacity_;
    }
    VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
    if(!oob.ok) {
        for(auto &r:regions_)if(r.arena) {r.arena->alias_scratch=nullptr;r.arena->alias_scratch_entries=0;}
        freeTables();regions_[0]={};regions_[1]={};context_=nullptr;streams_=nullptr;
        return kIOReturnIOError;
    }
    attached_=true;
    ArmSmmu4KStatus status=observe();
    if(status==ArmSmmu4KFault && !fault_streams_) {
        /* A transient CB0 fault from another process may still be latched while this new client VM attaches.
         * Clear it once and re-observe before failing createVm(). */
        if(NativeAdrenoGpuContext *ctx=NativeAdrenoGpuContextObject()) {
            uint32_t fault[4]={};
            if(!ctx->endFault(fault) && fault[0]) {
                IOLog("NativeAdrenoVm: attach cleared transient CB0 fault asid=%u fsr=%#x far=%#x/%#x syn=%#x\n",
                      asid(),fault[0],fault[1],fault[2],fault[3]);
                status=observe();
            }
        }
    }
    if(status)return fail(status,"attach");
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::detach()
{
    if(poisoned_ || objects_ || spanCount())return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    for(auto &r:regions_)if(r.arena) {r.arena->alias_scratch=nullptr;r.arena->alias_scratch_entries=0;}
    freeTables();
    attached_=false;regions_[0]={};regions_[1]={};context_=nullptr;streams_=nullptr;capacity_=mapping_capacity_=0;
    return kIOReturnSuccess;
}
void NativeAdrenoVm::freeTables()
{
    if(changes_)IODeleteData(changes_,ArmSmmu4KRange,capacity_);
    if(alias_scratch_)IODeleteData(alias_scratch_,uint32_t,capacity_);
    if(mappings_)IODeleteData(mappings_,Mapping,mapping_capacity_);
    if(order_)IODeleteData(order_,uint32_t,mapping_capacity_);
    if(publish_slots_)IODeleteData(publish_slots_,uint32_t,mapping_capacity_);
    index_.release();
    phys_index_.release();
    if(alias_edges_)IODeleteData(alias_edges_,AliasEdge,alias_edges_capacity_);
    alias_edges_=nullptr;alias_edges_count_=0;alias_edges_capacity_=0;
    imported_count_=imported_aliases_owned_=vm_maint_pins_=0;
    alias_degraded_=false;
    changes_=nullptr;alias_scratch_=nullptr;mappings_=nullptr;order_=nullptr;publish_slots_=nullptr;
    capacity_=mapping_capacity_=publish_count_=reassert_wc_count_=coherent_skip_count_=0;
    wc_dirty_recoveries_=0;
}
bool NativeAdrenoVm::growScratch(size_t needed)
{
    if(needed<=capacity_)return true;
    if(needed>UINT32_MAX || needed>SIZE_MAX/2/sizeof(ArmSmmu4KRange))return false;
    size_t size=capacity_*2;if(size<needed)size=needed;
    ArmSmmu4KRange *made=IONewData(ArmSmmu4KRange,size);
    if(!made)return false;
    uint32_t *scratch=IONewData(uint32_t,size);
    if(!scratch) {IODeleteData(made,ArmSmmu4KRange,size);return false;}
    IODeleteData(changes_,ArmSmmu4KRange,capacity_);IODeleteData(alias_scratch_,uint32_t,capacity_);
    changes_=made;alias_scratch_=scratch;capacity_=size;
    for(auto &r:regions_)if(r.arena) {r.arena->alias_scratch=alias_scratch_;r.arena->alias_scratch_entries=capacity_;}
    return true;
}
bool NativeAdrenoVm::growMappings()
{
    if(mapping_capacity_>SIZE_MAX/2/sizeof(Mapping))return false;
    const size_t size=mapping_capacity_*2;
    Mapping *made=IONewData(Mapping,size);
    if(!made)return false;
    uint32_t *order=IONewData(uint32_t,size);
    if(!order) {IODeleteData(made,Mapping,size);return false;}
    uint32_t *pub=IONewData(uint32_t,size);
    if(!pub) {IODeleteData(made,Mapping,size);IODeleteData(order,uint32_t,size);return false;}
    memset(made,0,sizeof(Mapping)*size);
    memcpy(made,mappings_,sizeof(Mapping)*mapping_capacity_);
    memcpy(order,order_,sizeof(uint32_t)*(order_count_[0]+order_count_[1]));
    memcpy(pub,publish_slots_,sizeof(uint32_t)*publish_count_);
    IODeleteData(mappings_,Mapping,mapping_capacity_);IODeleteData(order_,uint32_t,mapping_capacity_);
    IODeleteData(publish_slots_,uint32_t,mapping_capacity_);
    mappings_=made;order_=order;publish_slots_=pub;mapping_capacity_=size;
    return true;
}
IOReturn NativeAdrenoVm::invalidateAsid()
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    uint64_t offset=0;
    for(const auto &region:regions_)if(region.state && region.state->context_offset)offset=region.state->context_offset;
    if(!offset)return kIOReturnNotReady;
    VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
    if(!oob.ok)return kIOReturnIOError;
    ArmSmmu4KProgramResult r;
    const ArmSmmu4KStatus status=ArmSmmu4KSyncContextTlb(&io_,offset,context_->asid,0,budget_,&r);
    return status?fail(status,"invalidateAsid"):kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::findAddress(unsigned upper,size_t bytes,uint64_t alignment,uint64_t *out) const
{
    if(!out)return kIOReturnBadArgument;*out=0;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(upper>1 || !regions_[upper].arena || !bytes || (bytes&4095) || alignment<4096 ||
        (alignment&(alignment-1)))return kIOReturnBadArgument;
    const ArmSmmu4KLiveArena *a=regions_[upper].arena;
    uint64_t offset=0;
    for(size_t i=orderBegin(upper);;++i) {
        uint64_t rem=(a->iova+offset)&(alignment-1),padding=rem?alignment-rem:0;
        if(padding>a->bytes-offset)return kIOReturnNoResources;offset+=padding;
        if(bytes>a->bytes-offset)return kIOReturnNoResources;
        const Mapping *m=i<orderEnd(upper)?&mappings_[order_[i]]:nullptr;
        if(!m || (m->iova-a->iova>=offset && bytes<=m->iova-a->iova-offset))
            {*out=a->iova+offset;return kIOReturnSuccess;}
        uint64_t end=m->iova-a->iova+m->memory->bytes();
        if(end>offset)offset=end;
    }
}
IOReturn NativeAdrenoVm::preflight(const NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,bool exclusive) const
{
    if(!memory || upper>1 || !regions_[upper].arena || !memory->backed() || memory->quarantined() ||
        !memory->bytes() || !memory->spanCount() || !(permissions&ArmSmmu4KRead) || (permissions&~15u) ||
        writeback>1 || (shareability!=2 && shareability!=3))return kIOReturnBadArgument;
    const ArmSmmu4KLiveArena *a=regions_[upper].arena;
    if((iova&4095) || iova<a->iova || iova-a->iova>=a->bytes || memory->bytes()>a->bytes-(iova-a->iova))
        return kIOReturnBadArgument;
    {
        /* Mappings are sorted by address and disjoint: only the first one not wholly below iova can overlap (native addresses may end at
         * 2^64, so ends are compared as last bytes). */
        const size_t i=orderAt(upper,iova);
        if(i<orderEnd(upper) && mappings_[order_[i]].iova<=iova+(memory->bytes()-1))return kIOReturnBusy;
    }
    if(a->config.output_bits<32 || a->config.output_bits>48)return kIOReturnBadArgument;
    uint64_t offset=0,limit=UINT64_C(1)<<a->config.output_bits;
    uint64_t mem_phys_min=UINT64_MAX,mem_phys_max=0;
    for(size_t j=0;j<memory->spanCount();++j) {
        const auto &span=memory->spans()[j];
        if(span.offset!=offset || !span.physical || !span.bytes || ((span.physical|span.bytes)&4095) ||
            span.bytes>memory->bytes()-offset || span.physical>=limit || span.bytes>limit-span.physical)
            return kIOReturnBadArgument;
        for(const auto &r:regions_)if(r.arena && r.tables->overlaps(span.physical,span.bytes))return kIOReturnBadArgument;
        if(span.physical<mem_phys_min)mem_phys_min=span.physical;
        const uint64_t span_end=span.physical+span.bytes;
        if(span_end>mem_phys_max)mem_phys_max=span_end;
        offset+=span.bytes;
    }
    if(offset!=memory->bytes())return kIOReturnBadArgument;
    /* exclusive (exclusivePages): no mapped range can alias these pages in conflict, so the pass over every other class's ranges is
     * not needed. i568: this pass and the table transaction's walked every one of about 50000 ranges on each map, 0.6 ms of its 0.66. */
    if(exclusive)return kIOReturnSuccess;
    /* Only another cache/shareability/privilege class can conflict. Pages of this driver's own buffers are all in its ownership map:
     * an import none of whose pages is there can only alias another import, which phys_index_ tracks per 4 KiB PFN in O(1). */
    const unsigned mine=aliasClass(permissions,writeback,shareability);
    if(spanCount()==class_spans_[mine&15])return kIOReturnSuccess;
    if(!alias_scratch_ || memory->spanCount()>capacity_)return kIOReturnNoResources;
    const bool importsOnly=memory->imported() && !NativeAdrenoMemory::ownsAnyPage(memory->spans(),memory->spanCount());
    if(importsOnly && !alias_degraded_) {
        if(!phys_index_.count())return kIOReturnSuccess;
        bool need_fallback=false;
        for(size_t i=0;i<memory->spanCount() && !need_fallback;++i) {
            const auto &span=memory->spans()[i];
            const uint64_t end=span.physical+span.bytes;
            for(uint64_t pa=span.physical;pa<end;pa+=4096) {
                uint32_t owner=NativeAdrenoPhysPageIndex::kSlotUnknown,cnt=0;
                if(!phys_index_.findPage(pa>>12,&owner,&cnt))continue;
                if(cnt==1u && owner!=NativeAdrenoPhysPageIndex::kSlotUnknown && owner<high_) {
                    const Mapping &m=mappings_[owner];
                    if(m.memory && m.mapped_spans) {
                        if(aliasClass(m.permissions,m.writeback,m.shareability)!=mine)return kIOReturnBadArgument;
                        continue;
                    }
                }
                need_fallback=true;
                break;
            }
        }
        if(!need_fallback)return kIOReturnSuccess;
    }
    for(size_t i=0;i<memory->spanCount();++i)alias_scratch_[i]=(uint32_t)i;
    NativeAdrenoPhysicalIndex<NativeAdrenoPhysicalSpan> index(memory->spans(),alias_scratch_,memory->spanCount());
    for(size_t k=0;k<high_;++k) {
        const Mapping &m=mappings_[k];
        if(!m.memory || !m.mapped_spans || aliasClass(m.permissions,m.writeback,m.shareability)==mine)continue;
        if(importsOnly && !m.memory->imported())continue;
        if(m.phys_min<m.phys_max && (m.phys_max<=mem_phys_min || mem_phys_max<=m.phys_min))continue;
        for(size_t j=0;j<m.memory->spanCount();++j)
            if(index.overlaps(m.memory->spans()[j].physical,m.memory->spans()[j].bytes))return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
}
/* Whether no mapped range can alias memory's pages with another cache/shareability/privilege class. A buffer this driver allocated
 * owns its pages until its unmap has completed (the free waits for it). An import (a user range, usually an IOSurface, which any
 * process may import again) can alias only another import or a range of driver memory it covers: it is exclusive when every mapped
 * import has its class and none of its pages lies in a buffer of this driver (NativeAdrenoMemory::ownsAnyPage). i568: about 100
 * surface imports of 5000-6000 spans each, every one checked against every other range. */
bool NativeAdrenoVm::exclusivePages(const NativeAdrenoMemory *memory,unsigned cls) const
{
    if(!memory || !memory->imported())return true;   /* preflight refuses a null one */
    size_t imports=0;for(size_t k=0;k<16;++k)imports+=import_spans_[k];
    if(imports!=import_spans_[cls&15])return false;
    return !NativeAdrenoMemory::ownsAnyPage(memory->spans(),memory->spanCount());
}
NativeAdrenoVm::Mapping *NativeAdrenoVm::find(uint64_t handle)
{return const_cast<Mapping *>(static_cast<const NativeAdrenoVm *>(this)->find(handle));}
const NativeAdrenoVm::Mapping *NativeAdrenoVm::find(uint64_t handle) const
{
    const uint32_t slot=mappings_?index_.find(handle):UINT32_MAX;
    if(slot>=mapping_capacity_)return nullptr;
    const Mapping *m=&mappings_[slot];
    return m->handle==handle && m->memory?m:nullptr;
}
size_t NativeAdrenoVm::orderAt(unsigned upper,uint64_t iova) const
{
    size_t low=orderBegin(upper),high=orderEnd(upper);
    while(low<high) {
        const size_t mid=low+(high-low)/2;
        const Mapping &m=mappings_[order_[mid]];
        if(m.iova+(m.memory->bytes()-1)<iova)low=mid+1;else high=mid;
    }
    return low;
}
/* A mapping whose spans the table now holds takes its place in its region's order; its spans count for their region and class. */
void NativeAdrenoVm::insert(Mapping *record)
{
    const size_t at=orderAt(record->upper,record->iova),total=order_count_[0]+order_count_[1];
    memmove(order_+at+1,order_+at,(total-at)*sizeof(*order_));
    order_[at]=(uint32_t)(record-mappings_);++order_count_[record->upper];
    class_spans_[aliasClass(record->permissions,record->writeback,record->shareability)&15]+=record->spans;
    if(record->upper)upper_count_+=record->spans;else lower_count_+=record->spans;
}
bool NativeAdrenoVm::erase(Mapping *record)
{
    const size_t at=orderAt(record->upper,record->iova),total=order_count_[0]+order_count_[1];
    if(at>=orderEnd(record->upper) || order_[at]!=(uint32_t)(record-mappings_))return false;
    memmove(order_+at,order_+at+1,(total-at-1)*sizeof(*order_));
    --order_count_[record->upper];
    class_spans_[aliasClass(record->permissions,record->writeback,record->shareability)&15]-=record->spans;
    if(record->upper)upper_count_-=record->spans;else lower_count_-=record->spans;
    return true;
}
IOReturn NativeAdrenoVm::map(NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,uint64_t *handle)
{
    return mapInternal(memory,upper,iova,permissions,writeback,shareability,false,handle);
}
IOReturn NativeAdrenoVm::mapShared(NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,uint64_t *handle)
{
    return mapInternal(memory,upper,iova,permissions,writeback,shareability,true,handle);
}
IOReturn NativeAdrenoVm::mapInternal(NativeAdrenoMemory *memory,unsigned upper,uint64_t iova,
    unsigned permissions,unsigned writeback,unsigned shareability,bool shared,uint64_t *handle)
{
    if(!handle)return kIOReturnBadArgument;*handle=0;result_={};
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    PhaseClock clock;
    const unsigned cls=aliasClass(permissions,writeback,shareability)&15;
    /* Room for the new spans' table transaction and their alias index. */
    if(memory && memory->spanCount() && !growScratch(memory->spanCount()))return kIOReturnNoResources;
    const bool exclusive=exclusivePages(memory,cls);
    IOReturn checked=preflight(memory,upper,iova,permissions,writeback,shareability,exclusive);if(checked)return checked;
    if(next_handle_==UINT64_MAX)return kIOReturnNoResources;
    clock.lap(0,5); /* Previously omitted preflight; map slot 5 was unused. */
    const bool map_touches_smmu=(since_audit_+1u>=64u) ||
        (!regions_[upper].state->detached &&
         (regions_[upper].state->generation==0u || !regions_[upper].state->context_offset));
    VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_,map_touches_smmu);
    if(!oob.ok)return kIOReturnIOError;
    ArmSmmu4KStatus status=observeCheap();if(status)return fail(status,"map:observe");
    clock.lap(0,1);
    if(!index_.reserve(objects_+1))return kIOReturnNoMemory;   /* the handle's index cell is had before anything changes */
    checked=memory->holdForDevice();if(checked)return checked;
    Mapping *record=nullptr;
    for(;;) {
        for(size_t i=free_hint_;i<mapping_capacity_;++i)if(!mappings_[i].memory) {
            record=&mappings_[i];free_hint_=i+1;if(high_<i+1)high_=i+1;break;
        }
        if(record || !growMappings())break;
    }
    if(!record) {
        if(shared)memory->retireAfterQuiescence();
        else memory->quarantine();
        return fail(ArmSmmu4KStateMismatch,"map:slot");
    }
    *record={memory,0,iova,memory->spanCount(),0,permissions,writeback,shareability,0,upper};
    record->shared=shared;
    ++objects_;
    if(coherentMapping(writeback))native_adreno_coherent_skips[0]=native_adreno_coherent_skips[0]+1;
    else {
        checked=memory->publishForDevice(0,memory->bytes(),permissions&ArmSmmu4KWrite,distrust_write_combined_);
        if(checked)return fail(ArmSmmu4KIoError,"map:publish");
    }
    clock.lap(0,2);
    /* Every span in one table transaction (the scratch was grown to them). */
    const size_t spans=record->spans;
    ArmSmmu4KRange *changes=changes_;
    uint64_t phys_min=UINT64_MAX,phys_max=0;
    for(size_t i=0;i<spans;++i) {
        const auto &span=memory->spans()[i];
        changes[i]={iova+span.offset,span.physical,span.bytes,permissions,writeback,shareability};
        if(span.physical<phys_min)phys_min=span.physical;
        const uint64_t end=span.physical+span.bytes;
        if(end>phys_max)phys_max=end;
    }
    record->phys_min=spans?phys_min:0;
    record->phys_max=phys_max;
    /* preflight cleared the pages of conflicting aliases with every range of both regions (exclusive, or checked against the other
     * classes' ranges there), so the table transaction does not check them against the existing ranges a second time: that pass
     * sorted every other-class range on each import map (i35abaf83: imports not exclusive 1679 maps, 3.56 ms each, 79% of all map
     * time). */
    ArmSmmu4KLiveRegion lower=region(0),high=region(1);ArmSmmu4KLiveResult update;
    status=ArmSmmu4KLiveMapContextBatchExclusive(&io_,streams_->bank,context_,lower.arena?&lower:nullptr,
        high.arena?&high:nullptr,upper,&visibility_[upper],changes,spans,budget_,&update);
    if(status==ArmSmmu4KCapacity) {
        /* No table page could be had: the kit linked only empty tables and wrote no leaf, so the map is undone and the VM stays usable,
         * as a failed io-pgtable map returns -ENOMEM. */
        const size_t slot=size_t(record-mappings_);*record={};--objects_;if(slot<free_hint_)free_hint_=slot;
        if(memory->retireAfterQuiescence()!=kIOReturnSuccess)return fail(ArmSmmu4KStateMismatch,"map:cap-retire");
        result_.operation=status;
        return kIOReturnNoMemory;
    }
    if(status)return fail(status,"map:live");
    clock.lap(0,3);
    insert(record);record->mapped_spans=spans;result_.completed_spans=spans;
    if(memory->imported()) {
        import_spans_[cls]+=spans;
        trackImportedMap(record,(uint32_t)(record-mappings_));
        if(global_imports_)global_imports_->trackMap(memory);
    }
    clock.lap(0,4);clock.done(0,memory->bytes());
    {
        const unsigned kind=!memory->imported()?0:exclusive?1:2;
        native_adreno_vm_kind_us[kind][0]=native_adreno_vm_kind_us[kind][0]+1;
        native_adreno_vm_kind_us[kind][1]=native_adreno_vm_kind_us[kind][1]+clock.elapsed();
        native_adreno_vm_kind_us[kind][2]=native_adreno_vm_kind_us[kind][2]+spans;
    }
    record->handle=next_handle_++;*handle=record->handle;index_.insert(record->handle,(uint32_t)(record-mappings_));
    indexMappingAdd(record);
    result_.complete=true;return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::unmap(uint64_t handle)
{
    native_adreno_trace_stage=10;
    result_={};if(!attached_ || poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record)return kIOReturnBadArgument;
    if(record->jobs || record->maint_pins)return kIOReturnBusy;
    VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
    if(!oob.ok)return kIOReturnIOError;
    PhaseClock clock;
    ArmSmmu4KStatus status=observeCheap();
    native_adreno_trace_stage=11;
    if(status)return fail(status,"unmap:observe");
    clock.lap(1,1);
    const unsigned upper=record->upper;
    if(coherentMapping(record->writeback))native_adreno_coherent_skips[1]=native_adreno_coherent_skips[1]+1;
    else if(record->permissions&ArmSmmu4KWrite) {
        if(record->memory->acquireDeviceWrites(0,record->memory->bytes())!=kIOReturnSuccess)
            return fail(ArmSmmu4KIoError,"unmap:acquire");
    }
    clock.lap(1,2);
    /* The mapping's spans, as it mapped them, in one transaction; they are also the existing ranges the kit checks each leaf against
     * (the descriptor it must hold before it is cleared, which the kit then reads from the table). */
    const size_t spans=record->spans;
    if(spans!=record->mapped_spans || spans>capacity_ || record->memory->spanCount()!=spans)return fail(ArmSmmu4KStateMismatch,"unmap:spans");
    for(size_t i=0;i<spans;++i) {
        const auto &span=record->memory->spans()[i];
        changes_[i]={record->iova+span.offset,span.physical,span.bytes,record->permissions,record->writeback,record->shareability};
    }
    ArmSmmu4KLiveRegion lower=upper?region(0):region(0,changes_,spans),high=upper?region(1,changes_,spans):region(1);
    ArmSmmu4KLiveResult update;
    native_adreno_trace_stage=12;
    status=ArmSmmu4KLiveUpdateContextBatch(&io_,streams_->bank,context_,lower.arena?&lower:nullptr,
        high.arena?&high:nullptr,upper,&visibility_[upper],changes_,spans,0,budget_,&update);
    native_adreno_trace_stage=13;
    if(status)return fail(status,"unmap:live");
    clock.lap(1,3);
    if(!erase(record))return fail(ArmSmmu4KStateMismatch,"unmap:erase");
    record->mapped_spans=0;result_.completed_spans=spans;
    native_adreno_trace_stage=14;
    clock.lap(1,4);
    if(record->memory->retireAfterQuiescence()!=kIOReturnSuccess)return fail(ArmSmmu4KStateMismatch,"unmap:retire");
    clock.lap(1,5);clock.done(1,record->memory->bytes());
    if(record->memory->imported()) {
        import_spans_[aliasClass(record->permissions,record->writeback,record->shareability)&15]-=spans;
        trackImportedUnmap(record,(uint32_t)(record-mappings_));
        if(global_imports_)global_imports_->trackUnmap(record->memory);
    }
    {
        const unsigned kind=record->memory->bytes()<=(size_t)ArmSmmu4KTlbPageLimit*4096?3:4;   /* page TLBIs, else the ASID */
        native_adreno_vm_kind_us[kind][0]=native_adreno_vm_kind_us[kind][0]+1;
        native_adreno_vm_kind_us[kind][1]=native_adreno_vm_kind_us[kind][1]+clock.elapsed();
        native_adreno_vm_kind_us[kind][2]=native_adreno_vm_kind_us[kind][2]+spans;
    }
    index_.erase(record->handle);
    indexMappingRemove(record);
    const size_t slot=(size_t)(record-mappings_);if(slot<free_hint_)free_hint_=slot;
    *record={};--objects_;
    while(high_ && !mappings_[high_-1].memory)--high_;result_.complete=true;return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::describe(uint64_t handle,uint64_t *iova,size_t *bytes,
    unsigned *permissions) const
{
    if(!iova || !bytes || !permissions)return kIOReturnBadArgument;
    *iova=0;*bytes=0;*permissions=0;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    const Mapping *mapping=find(handle);if(!mapping)return kIOReturnBadArgument;
    *iova=mapping->iova;*bytes=mapping->memory->bytes();*permissions=mapping->permissions;
    return mapping->mapped_spans==mapping->spans?kIOReturnSuccess:kIOReturnNotReady;
}
/* TLBIALL of the bank before a submission. Where a table update has observed the bank's image (each region's whole-verification
 * update remembers its register offset), the invalidation alone: the image and faults were observed there and every 64th table
 * operation since (int-159: a submission spent 1.3 ms in the kernel, most of it reading SMMU registers). */
IOReturn NativeAdrenoVm::invalidateTlb()
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
    if(!oob.ok)return kIOReturnIOError;
    ArmSmmu4KProgramResult r;
    uint64_t offset=0;
    for(const auto &region:regions_)if(region.state && region.state->context_offset)offset=region.state->context_offset;
    const ArmSmmu4KStatus status=offset?ArmSmmu4KSyncContextTlb(&io_,offset,context_->asid,1,budget_,&r):
        ArmSmmu4KInvalidateAllOwnedContext(&io_,streams_->bank,context_,budget_,&r);
    return status?fail(status,"invalidateTlb"):kIOReturnSuccess;
}
/* uke (2026-11-07, as Snapintosh's sparse cache ownership: maintain only what the CPU wrote): the two preemption records are 2.2 MiB each
 * on this GPU (profile preempt_record_bytes 0x225000) and every submission cleaned and invalidated both whole: 4.4 MiB of the 4.6 MiB
 * maintained per submission (M34-M36: 11 passes of 414 KiB average per submission, about 4.5 GiB a minute). The CPU writes only the
 * record's first 64 bytes (NativeAdrenoPreempt::writeRecord, setRecordWptr) and reads only those (recordWord); the rest is the CP's
 * save area, which only the GPU writes. The whole record was maintained when it was mapped, so from then on only its first page is.
 * Boot argument uke-gpu-record-publish=1 restores the whole-record pass. */
static bool preemptRecordHeadOnly(uint64_t iova,size_t bytes)
{
    static int whole=-1;
    if(whole<0) {unsigned v=0;PE_parse_boot_argn("uke-gpu-record-publish",&v,sizeof v);whole=v?1:0;}
    return !whole && bytes>4096 && (iova==GpuPreemptRecordIova || iova==GpuPreemptRecord1Iova);
}
extern "C" {volatile uint64_t native_uke_record_head_only;}   /* submissions' record passes cut to their first page */
bool NativeAdrenoVm::mappingNeedsReassert(const Mapping &m)
{
    return m.memory && m.memory->reassertEligible() && m.spans;
}
bool NativeAdrenoVm::mappingCoherentSkip(const Mapping &m,uint32_t ioCoherent)
{
    return ioCoherent && m.writeback && m.memory && !(m.memory->imported() && m.memory->ownerUncached());
}
bool NativeAdrenoVm::mappingNeedsTrustedPublish(const Mapping &m,uint32_t ioCoherent)
{
    return m.memory && !mappingCoherentSkip(m,ioCoherent) && !m.memory->writeCombined() &&
        !m.memory->synchronized() && !(m.memory->imported() && m.memory->ownerUncached());
}
void NativeAdrenoVm::rebuildPublishIndex(uint32_t ioCoherent)
{
    publish_count_=0;
    coherent_skip_count_=0;
    for(size_t i=0;i<high_;++i) {
        Mapping &m=mappings_[i];
        m.publish_index=0;
        m.in_coherent_skip=false;
        if(!m.memory)continue;
        if(mappingCoherentSkip(m,ioCoherent)) {
            m.in_coherent_skip=true;
            ++coherent_skip_count_;
        } else if(mappingNeedsTrustedPublish(m,ioCoherent)) {
            publish_slots_[publish_count_++]=uint32_t(i);
            m.publish_index=uint32_t(publish_count_);
        }
    }
    publish_io_coherent_=ioCoherent;
}
void NativeAdrenoVm::indexMappingAdd(Mapping *record)
{
    const uint32_t slot=uint32_t(record-mappings_);
    record->in_reassert=mappingNeedsReassert(*record);
    if(record->in_reassert)++reassert_wc_count_;
    if(native_adreno_io_coherent!=publish_io_coherent_) {
        rebuildPublishIndex(native_adreno_io_coherent);
        return;
    }
    if(mappingCoherentSkip(*record,publish_io_coherent_)) {
        record->in_coherent_skip=true;
        ++coherent_skip_count_;
    } else if(mappingNeedsTrustedPublish(*record,publish_io_coherent_)) {
        publish_slots_[publish_count_++]=slot;
        record->publish_index=uint32_t(publish_count_);
    }
}
void NativeAdrenoVm::indexMappingRemove(Mapping *record)
{
    if(record->in_reassert && reassert_wc_count_)--reassert_wc_count_;
    record->in_reassert=false;
    if(record->in_coherent_skip && coherent_skip_count_)--coherent_skip_count_;
    record->in_coherent_skip=false;
    if(record->publish_index) {
        const size_t pos=record->publish_index-1;
        const size_t last=--publish_count_;
        if(pos!=last) {
            const uint32_t moved=publish_slots_[last];
            publish_slots_[pos]=moved;
            mappings_[moved].publish_index=uint32_t(pos+1);
        }
        record->publish_index=0;
    }
}
IOReturn NativeAdrenoVm::publishMapped()
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!distrust_write_combined_) {
        const uint32_t ioCoherent=native_adreno_io_coherent;
        if(ioCoherent!=publish_io_coherent_)rebuildPublishIndex(ioCoherent);
        if(coherent_skip_count_)native_adreno_coherent_skips[2]=native_adreno_coherent_skips[2]+uint32_t(coherent_skip_count_);
        for(size_t k=0;k<publish_count_;++k) {
            Mapping &m=mappings_[publish_slots_[k]];
            const bool head=preemptRecordHeadOnly(m.iova,m.memory->bytes());
            if(head)native_uke_record_head_only=native_uke_record_head_only+1;
            if(m.memory->publishForDevice(0,head?4096:m.memory->bytes(),true,false,NativeAdrenoPhaseSubmit))return fail(ArmSmmu4KIoError,"publishMapped");
            m.last_cpu_tag=0;
        }
        return kIOReturnSuccess;
    }
    for(size_t i=0;i<high_;++i) {
        Mapping &m=mappings_[i];
        if(!m.memory)continue;
        if(coherentMapping(m.writeback)) {native_adreno_coherent_skips[2]=native_adreno_coherent_skips[2]+1;continue;}
        const bool head=preemptRecordHeadOnly(m.iova,m.memory->bytes());
        if(head)native_uke_record_head_only=native_uke_record_head_only+1;
        if(m.memory->publishForDevice(0,head?4096:m.memory->bytes(),true,true,NativeAdrenoPhaseSubmit))return fail(ArmSmmu4KIoError,"publishMapped");
        m.last_cpu_tag=0;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::publishManifest(const NativeAdrenoVmManifestAccess *accesses,size_t count,bool complete,bool has_cpu_tags)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(count && !accesses)return kIOReturnBadArgument;
    native_adreno_manifest_stats[0]=native_adreno_manifest_stats[0]+1;
    for(size_t i=0;i<count;++i) {
        const Mapping *m=find(accesses[i].handle);
        if(!m || !m->memory)return kIOReturnBadArgument;
    }
    for(size_t i=0;i<count;++i) {
        if(accesses[i].pages_and_flags&NativeAdrenoAccessWrite) {
            if(Mapping *m=find(accesses[i].handle)) {
                m->surface_gen=m->surface_gen+1;
                native_adreno_manifest_stats[6]=native_adreno_manifest_stats[6]+1;
            }
        }
    }
    if(!complete || distrust_write_combined_) {
        native_adreno_manifest_stats[2]=native_adreno_manifest_stats[2]+1;
        return publishMapped();
    }
    const uint32_t ioCoherent=native_adreno_io_coherent;
    if(ioCoherent!=publish_io_coherent_)rebuildPublishIndex(ioCoherent);
    if(coherent_skip_count_)native_adreno_coherent_skips[2]=native_adreno_coherent_skips[2]+uint32_t(coherent_skip_count_);
    for(size_t k=0;k<publish_count_;++k) {
        Mapping &m=mappings_[publish_slots_[k]];
        if(m.memory->imported())continue;
        const bool head=preemptRecordHeadOnly(m.iova,m.memory->bytes());
        if(head)native_uke_record_head_only=native_uke_record_head_only+1;
        if(m.memory->publishForDevice(0,head?4096:m.memory->bytes(),true,false,NativeAdrenoPhaseSubmit))return fail(ArmSmmu4KIoError,"publishManifest");
        m.last_cpu_tag=0;
    }
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoVmManifestAccess &a=accesses[i];
        Mapping *m=find(a.handle);
        if(!m || !m->memory)return kIOReturnBadArgument;
        if(mappingCoherentSkip(*m,ioCoherent) || m->memory->writeCombined() ||
           (m->memory->imported() && m->memory->ownerUncached())) {
            native_adreno_manifest_stats[5]=native_adreno_manifest_stats[5]+1;
            continue;
        }
        if(has_cpu_tags && a.cpu_tag!=0 && m->last_cpu_tag==a.cpu_tag) {
            native_adreno_manifest_stats[4]=native_adreno_manifest_stats[4]+1;
            continue;
        }
        const size_t total=m->memory->bytes();
        const size_t off=size_t(a.offset_pages)<<12;
        if(off>=total)continue;
        const uint32_t pages=a.pages_and_flags&NativeAdrenoAccessPageCountMask;
        const size_t max_len=total-off;
        size_t len=pages==0?max_len:(size_t(pages)<<12);
        if(len>max_len)len=max_len;
        if(m->memory->publishForDevice(off,len,true,false,NativeAdrenoPhaseSubmit))return fail(ArmSmmu4KIoError,"publishManifest");
        native_adreno_manifest_stats[3]=native_adreno_manifest_stats[3]+1;
        m->last_cpu_tag=(off==0 && len==total && has_cpu_tags && a.cpu_tag!=0)?a.cpu_tag:0;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::surfaceGen(uint64_t handle,uint64_t *out_gen) const
{
    if(!out_gen)return kIOReturnBadArgument;*out_gen=0;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    const Mapping *m=find(handle);
    if(!m || !m->memory)return kIOReturnBadArgument;
    *out_gen=m->surface_gen;
    return kIOReturnSuccess;
}
static bool extractWriteTarget(const NativeAdrenoMemory *memory,NativeAdrenoWriteTarget *out)
{
    if(!memory || !out)return false;
    const size_t sc=memory->spanCount();
    const NativeAdrenoPhysicalSpan *spans=memory->spans();
    if(!sc || !spans)return false;
    const uint64_t byte_len=memory->bytes();
    const uint64_t first_pa=spans[0].physical;
    const NativeAdrenoPhysicalSpan &last_span=spans[sc-1];
    const uint64_t last_pa=last_span.bytes>=4096u?last_span.physical+last_span.bytes-4096u:last_span.physical;
    uint64_t mid_pa=first_pa;
    const uint64_t mid_off=(byte_len/2u)&~4095ull;
    uint64_t acc=0;
    for(size_t si=0;si<sc;++si) {
        if(mid_off>=acc && mid_off<acc+spans[si].bytes) {
            mid_pa=spans[si].physical+(mid_off-acc);
            break;
        }
        acc+=spans[si].bytes;
    }
    *out={first_pa,mid_pa,last_pa,byte_len};
    return true;
}
bool NativeAdrenoVm::extractSurfaceTarget(const NativeAdrenoMemory *memory,NativeAdrenoWriteTarget *out)
{
    return extractWriteTarget(memory,out);
}
bool NativeAdrenoVm::describeSurfaceTarget(uint64_t handle,NativeAdrenoWriteTarget *out) const
{
    if(!attached_ || poisoned_ || !out)return false;
    const Mapping *m=find(handle);
    if(!m || !m->memory || !m->memory->imported() || m->mapped_spans!=m->spans)return false;
    return extractWriteTarget(m->memory,out);
}
bool NativeAdrenoVm::collectWriteTargets(const NativeAdrenoVmManifestAccess *accesses,size_t count,bool complete,
    NativeAdrenoWriteTarget *out,uint8_t max_out,uint8_t *out_count) const
{
    if(out_count)*out_count=0;
    if(!complete || !attached_ || poisoned_ || !out || !out_count)return false;
    if(count && !accesses)return false;
    uint8_t n=0;
    for(size_t i=0;i<count;++i) {
        if(!(accesses[i].pages_and_flags&NativeAdrenoAccessWrite))continue;
        const Mapping *m=find(accesses[i].handle);
        if(!m || !m->memory)return false;
        NativeAdrenoWriteTarget target{};
        if(!extractWriteTarget(m->memory,&target))return false;
        bool dup=false;
        for(uint8_t k=0;k<n;++k) {
            if(out[k].first_pa==target.first_pa && out[k].mid_pa==target.mid_pa &&
               out[k].last_pa==target.last_pa && out[k].byte_len==target.byte_len) {dup=true;break;}
        }
        if(dup)continue;
        if(n>=max_out)return false;
        out[n++]=target;
    }
    *out_count=n;
    return true;
}
IOReturn NativeAdrenoVm::publishRange(uint64_t iova,size_t bytes) const
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        const size_t offset=(size_t)(iova-m.iova);
        if(bytes>SIZE_MAX-offset || offset+bytes>SIZE_MAX-4095)return kIOReturnBadArgument;
        if(coherentMapping(m.writeback))return kIOReturnSuccess;
        const size_t first=(size_t)(iova-m.iova)&~(size_t)4095;
        size_t end=((size_t)(iova-m.iova)+bytes+4095)&~(size_t)4095;
        if(end>m.memory->bytes())end=m.memory->bytes();
        return m.memory->publishForDevice(first,end-first,true,true,NativeAdrenoPhaseSubmit);
    }
    return kIOReturnBadArgument;
}
bool NativeAdrenoVm::gpuWord(uint64_t iova,uint32_t *word) const
{
    uint64_t d=0;unsigned level=0;
    const uint64_t pa=walkDiag(iova,&d,&level);
    return pa && native_adreno_dram_read32 && !native_adreno_dram_read32(pa,word);
}
unsigned NativeAdrenoVm::kindAt(uint64_t iova) const
{
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        return (m.memory->system()?1u:0u)|(m.memory->writeCombined()?2u:0u)|(m.memory->imported()?4u:0u)|
            (m.memory->mapping()?8u:0u)|(coherentMapping(m.writeback)?16u:0u);
    }
    return 32u;
}
IOReturn NativeAdrenoVm::acquireImported()
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || !m.memory->imported() || !(m.permissions&ArmSmmu4KWrite))continue;
        if(coherentMapping(m.writeback)) {native_adreno_coherent_skips[3]=native_adreno_coherent_skips[3]+1;continue;}
        if(m.memory->acquireDeviceWrites(0,m.memory->bytes(),NativeAdrenoPhaseComplete))return fail(ArmSmmu4KIoError,"acquireImported");
    }
    return kIOReturnSuccess;
}
static bool sortSpansByPhysical(const NativeAdrenoPhysicalSpan *spans,uint32_t *order,size_t count)
{
    for(size_t i=0;i<count;++i)order[i]=(uint32_t)i;
    auto less=[&](uint32_t a,uint32_t b) {
        return spans[a].physical<spans[b].physical ||
            (spans[a].physical==spans[b].physical && spans[a].bytes<spans[b].bytes);
    };
    auto sift=[&](size_t root,size_t n) {
        while(root<n/2) {
            size_t child=root*2+1;
            if(child+1<n && less(order[child],order[child+1]))++child;
            if(!less(order[root],order[child]))break;
            uint32_t t=order[root];order[root]=order[child];order[child]=t;root=child;
        }
    };
    for(size_t i=count/2;i-->0;)sift(i,count);
    for(size_t n=count;n>1;) {
        --n;
        uint32_t t=order[0];order[0]=order[n];order[n]=t;
        sift(0,n);
    }
    bool self_overlap=false;
    for(size_t i=1;i<count;++i) {
        const auto &prev=spans[order[i-1]];
        const auto &curr=spans[order[i]];
        if(prev.physical+prev.bytes>curr.physical) {self_overlap=true;break;}
    }
    return self_overlap;
}
bool NativeAdrenoVm::addAliasEdge(uint32_t s1,uint32_t s2)
{
    if(s1==s2) {
        if(s1<mapping_capacity_)mappings_[s1].alias_flags|=AliasSelf;
        return true;
    }
    const uint32_t a=s1<s2?s1:s2,b=s1<s2?s2:s1;
    for(size_t i=0;i<alias_edges_count_;++i) {
        if(alias_edges_[i].a==a && alias_edges_[i].b==b)return true;
    }
    if(alias_edges_count_>=alias_edges_capacity_) {
        const size_t next=alias_edges_capacity_?alias_edges_capacity_*2:64;
        if(next>SIZE_MAX/sizeof(AliasEdge)) {alias_degraded_=true;return false;}
        AliasEdge *made=IONewData(AliasEdge,next);
        if(!made) {alias_degraded_=true;return false;}
        if(alias_edges_) {
            memcpy(made,alias_edges_,alias_edges_count_*sizeof(AliasEdge));
            IODeleteData(alias_edges_,AliasEdge,alias_edges_capacity_);
        }
        alias_edges_=made;alias_edges_capacity_=next;
    }
    alias_edges_[alias_edges_count_++]={a,b};
    if(a<mapping_capacity_)++mappings_[a].alias_peers;
    if(b<mapping_capacity_)++mappings_[b].alias_peers;
    return true;
}
void NativeAdrenoVm::removeAliasEdgesFor(uint32_t slot)
{
    size_t i=0;
    while(i<alias_edges_count_) {
        const AliasEdge e=alias_edges_[i];
        if(e.a==slot || e.b==slot) {
            if(e.a<mapping_capacity_ && mappings_[e.a].alias_peers)--mappings_[e.a].alias_peers;
            if(e.b<mapping_capacity_ && mappings_[e.b].alias_peers)--mappings_[e.b].alias_peers;
            alias_edges_[i]=alias_edges_[--alias_edges_count_];
        } else {
            ++i;
        }
    }
}
void NativeAdrenoVm::trackImportedMap(Mapping *record,uint32_t my_slot)
{
    ++imported_count_;
    const NativeAdrenoMemory *memory=record->memory;
    const NativeAdrenoPhysicalSpan *spans=memory->spans();
    const size_t sc=memory->spanCount();
    if(NativeAdrenoMemory::ownsAnyPage(spans,sc)) {
        record->alias_flags|=AliasOwned;
        ++imported_aliases_owned_;
    }
    if(alias_degraded_)return;
    if(my_slot>=NativeAdrenoPhysPageIndex::kSlotUnknown) {
        alias_degraded_=true;
        return;
    }
    const size_t bo_4k_pages=memory->bytes()>>12;
    if(bo_4k_pages>SIZE_MAX-phys_index_.count() || !phys_index_.reserve(phys_index_.count()+bo_4k_pages)) {
        alias_degraded_=true;
        return;
    }
    bool need_exact_scan=false;
    for(size_t si=0;si<sc && !alias_degraded_;++si) {
        const uint64_t base=spans[si].physical;
        const uint64_t end=base+spans[si].bytes;
        for(uint64_t pa=base;pa<end;pa+=4096) {
            uint32_t owner=NativeAdrenoPhysPageIndex::kSlotUnknown;
            const auto res=phys_index_.addPage(pa>>12,my_slot,&owner);
            switch(res) {
            case NativeAdrenoPhysPageIndex::InsertedUnique:
                break;
            case NativeAdrenoPhysPageIndex::DuplicateSameSlot:
                record->alias_flags|=AliasSelf;
                break;
            case NativeAdrenoPhysPageIndex::CollidedWithOwner:
                if(!addAliasEdge(my_slot,owner)) {alias_degraded_=true;}
                break;
            case NativeAdrenoPhysPageIndex::CollidedMultiOrUnknown:
                need_exact_scan=true;
                break;
            case NativeAdrenoPhysPageIndex::Saturated:
            case NativeAdrenoPhysPageIndex::Full:
                alias_degraded_=true;
                break;
            }
            if(alias_degraded_)break;
        }
    }
    if(!alias_degraded_ && need_exact_scan) {
        if(!alias_scratch_ || sc>capacity_) {
            alias_degraded_=true;
            return;
        }
        if(sortSpansByPhysical(spans,alias_scratch_,sc))record->alias_flags|=AliasSelf;
        for(size_t i=0;i<sc;++i)alias_scratch_[i]=(uint32_t)i;
        NativeAdrenoPhysicalIndex<NativeAdrenoPhysicalSpan> idx(spans,alias_scratch_,sc);
        for(size_t k=0;k<high_ && !alias_degraded_;++k) {
            if(k==my_slot)continue;
            const Mapping &other=mappings_[k];
            if(!other.memory || !other.mapped_spans || !other.memory->imported())continue;
            if(other.phys_max<=record->phys_min || record->phys_max<=other.phys_min)continue;
            const NativeAdrenoPhysicalSpan *osp=other.memory->spans();
            const size_t osc=other.memory->spanCount();
            for(size_t j=0;j<osc;++j) {
                if(idx.overlaps(osp[j].physical,osp[j].bytes)) {
                    if(!addAliasEdge(my_slot,(uint32_t)k))alias_degraded_=true;
                    break;
                }
            }
        }
    }
}
void NativeAdrenoVm::trackImportedUnmap(Mapping *record,uint32_t my_slot)
{
    if(record->alias_flags&AliasOwned) {
        if(imported_aliases_owned_)--imported_aliases_owned_;
    }
    if(record->alias_peers>0)removeAliasEdgesFor(my_slot);
    if(!alias_degraded_) {
        const NativeAdrenoPhysicalSpan *spans=record->memory->spans();
        const size_t sc=record->memory->spanCount();
        for(size_t si=0;si<sc;++si) {
            const uint64_t base=spans[si].physical;
            const uint64_t end=base+spans[si].bytes;
            for(uint64_t pa=base;pa<end;pa+=4096)phys_index_.removePage(pa>>12,my_slot);
        }
    }
    if(imported_count_)--imported_count_;
    if(!imported_count_) {
        phys_index_.release();
        alias_edges_count_=0;
        imported_aliases_owned_=0;
        alias_degraded_=false;
    }
}
bool NativeAdrenoVm::needsAcquireWork() const
{
    if(!attached_ || poisoned_)return false;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || !m.memory->imported() || !(m.permissions&ArmSmmu4KWrite))continue;
        if(coherentMapping(m.writeback))continue;
        if(m.memory->needsAcquireDeviceWrites())return true;
    }
    return false;
}
NativeAdrenoVm::AcquireCollect NativeAdrenoVm::collectAcquireFallback(uint64_t vm_next,AcquireItem *out,size_t capacity,size_t *count)
{
    if(!out || !count || *count>capacity)return AcquireCollect::Error;
    if(!attached_ || poisoned_)return AcquireCollect::Error;
    const size_t start=*count;
    size_t local=0;
    uint32_t coh=0;
    for(size_t i=0;i<high_;++i) {
        Mapping &m=mappings_[i];
        if(!m.memory || !m.memory->imported() || !(m.permissions&ArmSmmu4KWrite))continue;
        if(coherentMapping(m.writeback)) {++coh;continue;}
        if(!m.memory->needsAcquireDeviceWrites())continue;
        if(start+local>=capacity)return AcquireCollect::Overflow;
        const uint32_t dec=(!vm_next || m.handle<vm_next)?1u:0u;
        out[start+local++]={this,m.handle,m.memory,0,m.memory->bytes(),dec,kIOReturnSuccess};
    }
    native_adreno_coherent_skips[3]=native_adreno_coherent_skips[3]+coh;
    for(size_t i=0;i<high_;++i) {
        Mapping &m=mappings_[i];
        if(!m.memory || !m.memory->imported() || !(m.permissions&ArmSmmu4KWrite) ||
           coherentMapping(m.writeback))continue;
        if(!m.memory->needsAcquireDeviceWrites() && (!vm_next || m.handle<vm_next) && m.gpu_write_jobs)--m.gpu_write_jobs;
    }
    for(size_t i=0;i<local;++i) {
        Mapping *m=find(out[start+i].vm_handle);
        if(m) {++m->maint_pins;++vm_maint_pins_;}
    }
    *count=start+local;
    return local?AcquireCollect::Collected:AcquireCollect::DoneInline;
}
IOReturn NativeAdrenoVm::finishAcquireItem(uint64_t vm_handle,uint32_t gpu_write_dec,IOReturn item_status)
{
    Mapping *m=find(vm_handle);
    if(m) {
        if(m->maint_pins) {--m->maint_pins;if(vm_maint_pins_)--vm_maint_pins_;}
        if(item_status==kIOReturnSuccess && gpu_write_dec)
            m->gpu_write_jobs=m->gpu_write_jobs>gpu_write_dec?m->gpu_write_jobs-gpu_write_dec:0;
    }
    if(item_status!=kIOReturnSuccess)return fail(ArmSmmu4KIoError,"finishAcquireItem");
    return kIOReturnSuccess;
}
void NativeAdrenoVm::unpinAcquireItem(uint64_t vm_handle)
{
    Mapping *m=find(vm_handle);
    if(m && m->maint_pins) {--m->maint_pins;if(vm_maint_pins_)--vm_maint_pins_;}
}
bool NativeAdrenoVm::hasPinnedConflict(const NativeAdrenoVmManifestAccess *manifest,size_t manifest_count,
    bool manifest_complete,const uint64_t *ib_handles,size_t ib_count,bool cross_vm_retiring) const
{
    if(!vm_maint_pins_ && !cross_vm_retiring)return false;
    for(size_t i=0;i<ib_count;++i) {
        const Mapping *m=find(ib_handles[i]);
        if(!m || m->maint_pins || m->alias_peers || m->alias_flags ||
           (cross_vm_retiring && m->memory && m->memory->imported()))return true;
    }
    if(!manifest || !manifest_complete || alias_degraded_ || imported_aliases_owned_>0)return true;
    for(size_t ei=0;ei<manifest_count;++ei) {
        const Mapping *m=find(manifest[ei].handle);
        if(!m || m->maint_pins || m->alias_peers || m->alias_flags ||
           (cross_vm_retiring && m->memory && m->memory->imported()))return true;
    }
    return false;
}
IOReturn NativeAdrenoVm::sampleWord(uint64_t iova,uint32_t *cached,uint32_t *dram) const
{
    if(!cached || !dram)return kIOReturnBadArgument;
    *cached=*dram=~0u;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(iova&3)return kIOReturnBadArgument;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        const size_t offset=(size_t)(iova-m.iova);
        if(m.memory->mapping())*cached=static_cast<const volatile uint32_t *>(m.memory->mapping())[offset/4];
        for(size_t j=0;j<m.memory->spanCount();++j) {
            const auto &span=m.memory->spans()[j];
            if(offset<span.offset || offset-span.offset>=span.bytes)continue;
            uint32_t value=0;
            /* DRAM first: the cached reader writes its line back, so read after it DRAM would always agree (int-099). */
            if(native_adreno_dram_read32 && !native_adreno_dram_read32(span.physical+(offset-span.offset),&value))*dram=value;
            /* A write-combined BO's own mapping is non-cacheable: read the cacheable alias instead, so a dirty line is still seen. */
            if(native_adreno_cached_read32 && !native_adreno_cached_read32(span.physical+(offset-span.offset),&value))*cached=value;
            break;
        }
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}
IOReturn NativeAdrenoVm::reassertWriteCombined(uint32_t *reset) const
{
    if(!reset)return kIOReturnBadArgument;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!reassert_wc_count_)return kIOReturnSuccess;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory)continue;
        const IOReturn status=m.memory->reassertWriteCombined(reset);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
bool NativeAdrenoVm::inspectAt(uint64_t iova,bool *is_system,unsigned int *cache_attr) const
{
    if(is_system)*is_system=false;
    if(cache_attr)*cache_attr=~0u;
    if(!attached_ || poisoned_)return false;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        if(is_system)*is_system=m.memory->system();
        if(cache_attr) {
            const size_t offset=(size_t)(iova-m.iova);
            for(size_t j=0;j<m.memory->spanCount();++j) {
                const auto &span=m.memory->spans()[j];
                if(offset<span.offset || offset-span.offset>=span.bytes)continue;
                unsigned int attr=0;
                if(NativeAdrenoQueryPageCacheAttr(span.physical+(offset-span.offset),&attr))*cache_attr=attr;
                break;
            }
        }
        return true;
    }
    return false;
}
IOReturn NativeAdrenoVm::reassertWriteCombinedAt(uint64_t iova,uint32_t *reset,bool *is_system,unsigned int *cache_attr) const
{
    if(!reset)return kIOReturnBadArgument;
    if(is_system)*is_system=false;
    if(cache_attr)*cache_attr=~0u;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        if(is_system)*is_system=m.memory->system();
        if(cache_attr) {
            const size_t offset=(size_t)(iova-m.iova);
            for(size_t j=0;j<m.memory->spanCount();++j) {
                const auto &span=m.memory->spans()[j];
                if(offset<span.offset || offset-span.offset>=span.bytes)continue;
                unsigned int attr=0;
                if(NativeAdrenoQueryPageCacheAttr(span.physical+(offset-span.offset),&attr))*cache_attr=attr;
                break;
            }
        }
        return m.memory->forceReassertWriteCombined(reset);
    }
    return kIOReturnNotFound;
}
IOReturn NativeAdrenoVm::auditRange(uint64_t iova,size_t bytes,uint32_t *lines,uint32_t *dirty,uint32_t *stale) const
{
    if(!lines || !dirty || !stale)return kIOReturnBadArgument;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!native_adreno_line_audit)return kIOReturnUnsupported;
    if(!bytes || iova>UINT64_MAX-bytes)return kIOReturnBadArgument;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        if(!m.memory->writeCombined())return kIOReturnSuccess;   /* maintained before every submission anyway */
        /* Whole lines; the range is clipped to its BO. */
        size_t at=(size_t)(iova-m.iova)&~(size_t)63;
        const size_t end=(size_t)(iova-m.iova)+bytes>m.memory->bytes()?m.memory->bytes():(size_t)(iova-m.iova)+bytes;
        while(at<end) {
            const NativeAdrenoPhysicalSpan *span=nullptr;
            for(size_t j=0;j<m.memory->spanCount();++j) {
                const auto &s=m.memory->spans()[j];
                if(at>=s.offset && at-s.offset<s.bytes) {span=&s;break;}
            }
            if(!span)return kIOReturnBadArgument;
            const uint64_t physical=span->physical+(at-span->offset);
            size_t chunk=4096-(size_t)(physical&4095);
            if(chunk>span->offset+span->bytes-at)chunk=span->offset+span->bytes-at;
            if(chunk>end-at)chunk=(end-at+63)&~(size_t)63;
            if(native_adreno_line_audit(physical,chunk,dirty,stale))return kIOReturnIOError;
            *lines+=(uint32_t)(chunk/64);at+=chunk;
        }
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}
/* The DRAM word at offset of memory, through the board's uncached reader: system memory has no kernel mapping. */
static bool dramWord(const NativeAdrenoMemory &memory,size_t offset,uint32_t *value)
{
    if(!native_adreno_dram_read32)return false;
    for(size_t j=0;j<memory.spanCount();++j) {
        const auto &span=memory.spans()[j];
        if(offset>=span.offset && offset-span.offset<span.bytes)return !native_adreno_dram_read32(span.physical+(offset-span.offset),value);
    }
    return false;
}
IOReturn NativeAdrenoVm::peekWords(uint64_t iova,uint32_t *out,size_t count) const
{
    if(!out || !attached_ || poisoned_)return kIOReturnBadArgument;
    for(size_t k=0;k<count;++k)out[k]=0;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        const size_t offset=(size_t)(iova-m.iova);
        if(!m.memory->mapping()) {
            for(size_t k=0;k<count && offset+4*k+4<=m.memory->bytes();++k)
                if(!dramWord(*m.memory,offset+4*k,&out[k]))return kIOReturnUnsupported;
            return kIOReturnSuccess;
        }
        for(size_t k=0;k<count && offset+4*k+4<=m.memory->bytes();++k)out[k]=static_cast<const volatile uint32_t *>(m.memory->mapping())[offset/4+k];
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}
IOReturn NativeAdrenoVm::peekWordsUncached(uint64_t iova,uint32_t *out,size_t count) const
{
    if(!out || !attached_ || poisoned_ || !count)return kIOReturnBadArgument;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(!m.memory || iova<m.iova || iova-m.iova>=m.memory->bytes())continue;
        if(!m.memory->mapping())return peekWords(iova,out,count);   /* read from DRAM already */
        const size_t offset=(size_t)(iova-m.iova),first=offset&~(size_t)4095;
        const size_t end=offset+4*count<m.memory->bytes()?offset+4*count:m.memory->bytes();
        const size_t bytes=((end+4095)&~(size_t)4095)-first;
        IOReturn status=NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(m.memory->mapping())+first,bytes,NativeAdrenoCleanInvalidate);
        NativeAdrenoNotePhase(NativeAdrenoPhaseDiagnostic,bytes);
        if(status)return status;
        return peekWords(iova,out,count);
    }
    return kIOReturnBadArgument;
}
uint64_t NativeAdrenoVm::walkDiag(uint64_t iova,uint64_t *descriptor,unsigned *level) const
{
    if(!descriptor || !level)return 0;
    *descriptor=0;*level=0xff;
    const NativeAdrenoVmRegion &r=regions_[0];
    if(!attached_ || !r.state || !r.tables)return 0;
    const uint64_t out=UINT64_C(0x0000fffffffff000);
    uint64_t table=r.state->tables.root_physical;
    for(unsigned l=r.state->tables.start_level;l<=3;++l) {
        const volatile uint64_t *words=r.tables->mappingOf(table);
        if(!words)return 0;
        const uint64_t d=words[(iova>>(12+9*(3-l)))&511];
        *descriptor=d;*level=l;
        if((d&3)!=3)return 0;   /* invalid, or a block (never used: only 4 KiB leaves) */
        if(l==3)return (d&out)|(iova&4095);
        table=d&out;
    }
    return 0;
}
bool NativeAdrenoVm::leafPhysical(uint64_t target,uint64_t *physical) const
{
    if(!physical || !attached_)return false;
    for(const auto &region:regions_) {
        const NativeAdrenoTablePages *tables=region.tables;
        if(!tables)continue;
        for(size_t p=0;p<tables->pageCount();++p) {
            const volatile uint64_t *words=tables->pageMapping(p);
            for(size_t i=0;i<512;++i) {
                const uint64_t d=words[i];
                if((d&3)==3 && (d&UINT64_C(0x0000fffffffff000))==target) {*physical=tables->pagePhysical(p)+8*i;return true;}
            }
        }
    }
    return false;
}
uint64_t NativeAdrenoVm::handleAt(uint64_t iova) const
{
    if(!attached_ || !mappings_)return 0;
    for(size_t i=0;i<high_;++i) {
        const Mapping &m=mappings_[i];
        if(m.memory && iova>=m.iova && iova-m.iova<m.memory->bytes())return m.handle;
    }
    return 0;
}
IOReturn NativeAdrenoVm::faultState(uint32_t out[4]) const
{
    if(!out || !attached_ || poisoned_)return kIOReturnBadArgument;
    uint64_t offset=0;
    for(const auto &region:regions_)if(region.state && region.state->context_offset)offset=region.state->context_offset;
    if(!offset)return kIOReturnNotReady;
    VmOobScope oob(oob_acquire_,oob_release_,oob_cookie_);
    if(!oob.ok)return kIOReturnIOError;
    static const uint32_t regs[4]={0x58,0x60,0x64,0x68};
    for(unsigned i=0;i<4;++i)if(io_.read32(io_.cookie,(size_t)offset+regs[i],&out[i]))return kIOReturnIOError;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::holdJob(uint64_t handle)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record)return kIOReturnBadArgument;
    if(record->jobs==UINT32_MAX)return kIOReturnNoResources;
    IOReturn status=record->memory->holdForDevice();if(status)return status;
    ++record->jobs;return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::noteUse(uint64_t handle,uint64_t fence)
{
    if(!fence || fence>UINT32_MAX)return kIOReturnBadArgument;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record)return kIOReturnBadArgument;
    if(!record->last_use || NativeAdrenoFenceAfter(uint32_t(fence),uint32_t(record->last_use)))
        record->last_use=fence;
    return kIOReturnSuccess;
}
uint64_t NativeAdrenoVm::lastUse(uint64_t handle) const
{
    if(!attached_ || poisoned_)return 0;
    const Mapping *record=find(handle);
    return record?record->last_use:0;
}
IOReturn NativeAdrenoVm::retireJobAfterCompletion(uint64_t handle,uint64_t fence)
{
    if(fence>UINT32_MAX)return kIOReturnBadArgument;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    Mapping *record=find(handle);if(!record || !record->jobs)return kIOReturnBadArgument;
    IOReturn status=record->memory->retireAfterQuiescence();if(status)return status;
    --record->jobs;
    /* Job references still protect any other uses. Clear the retired watermark
     * before it can age out of the half-range comparison while the BO is idle. */
    if(fence && record->last_use==fence)record->last_use=0;
    return kIOReturnSuccess;
}
