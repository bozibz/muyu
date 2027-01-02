/* SPDX-License-Identifier: MIT */
/* GpuDevice's memory: what programs make and share, and when its pages are the GPU's. */
#include "GpuDevice.h"
#include <IOKit/IOLib.h>

namespace {
/* Bounded surface residency windows (1 tick ~= 1 s):
 * - IdleTicksHot (8 s): outlives userland SurfaceLruCache (4-6 s) and Safari 5 s stages while
 *   surface_bytes_ <= softSurfaceCap() and total wired memory is below pressure.
 * - IdleTicksPressure (2 s): tightens back to 2 ticks whenever surface_bytes_ exceeds the soft cap
 *   or total wired memory approaches budget_bytes.
 * - OrphanTicks (2 s): short bounded grace window for recently-used wired surfaces whose handle
 *   count briefly hits 0 (WebKit.GPU -> WindowServer handoff or IOSurfacePool reuse), capped by
 *   OrphanMaxCount / orphanSurfaceCap() and evicted first on memory pressure or final close.
 * Caps scale proportionally with budget_bytes / non-reserved usable budget so 8 GB & 12 GB tablets
 * fit full Retina working sets (~94 WebKit IOSurfaces ~= 1.7 GiB on 12 GB) while strictly respecting
 * render_reserve and underPressureLocked(). */
enum : uint32_t {
    IdleTicksHot=8,
    IdleTicksPressure=2,
    OrphanTicks=2,
    OrphanMaxCount=128,
};
constexpr uint64_t SoftSurfaceCapBytes=UINT64_C(2560)<<20;
constexpr uint64_t OrphanSurfaceCapBytes=UINT64_C(1024)<<20;
constexpr uint64_t pageUp(uint64_t bytes) {return (bytes+GpuPageSize-1)&~uint64_t(GpuPageSize-1);}
inline uint32_t absToUsSat(uint64_t abs_ticks)
{
    const uint64_t us=a830AbsToNs(abs_ticks)/1000ull;
    return us>UINT32_MAX?UINT32_MAX:uint32_t(us);
}
}

/* ---- buffers */

/* Not its surfaces: any program can make those. */
uint64_t GpuDevice::keptLocked() const
{
    uint64_t has=0;
    for(const GpuConnection *c=connections_;c;c=c->next)if(c->render_server)has+=c->bytes;
    return has<config_.render_reserve?config_.render_reserve-has:0;
}

uint64_t GpuDevice::softSurfaceCapLocked() const
{
    const uint64_t limit=config_.info.budget_bytes;
    const uint64_t kept=keptLocked();
    const uint64_t usable=limit>kept?limit-kept:0;
    /* 3/8 of usable non-reserved budget (= half of the 3/4 pressure threshold), clamped to 2.5 GiB. */
    const uint64_t scaled=usable?(usable/8)*3:(limit/4);
    return scaled<SoftSurfaceCapBytes?scaled:SoftSurfaceCapBytes;
}
uint64_t GpuDevice::orphanSurfaceCap() const
{
    const uint64_t eighth=config_.info.budget_bytes/8;
    return eighth<OrphanSurfaceCapBytes?eighth:OrphanSurfaceCapBytes;
}
bool GpuDevice::underPressureLocked() const
{
    const uint64_t limit=config_.info.budget_bytes;
    const uint64_t kept=keptLocked();
    const uint64_t usable=limit>kept?limit-kept:0;
    return wired_>usable-usable/4;
}
bool GpuDevice::hasOpenConnectionLocked() const
{
    for(const GpuConnection *c=connections_;c;c=c->next)if(!c->closed)return true;
    return false;
}

IOReturn GpuDevice::charge(uint64_t bytes,bool render_server)
{
    for(unsigned pass=0;;++pass) {
        {
            GpuHeld held(lock_);
            if(wired_+bytes+(render_server?0:keptLocked())<=config_.info.budget_bytes) {wired_+=bytes;return kIOReturnSuccess;}
        }
        if(pass==0)sweep(false);                       /* what was closed or aged out may be all that is missing */
        else if(pass==1) {
            /* Urgent reclaim: evict orphans then oldest-idle wired surfaces one by one until budget fits. */
            bool ok=false;
            while(giveBack(true)) {
                GpuHeld held(lock_);
                if(wired_+bytes+(render_server?0:keptLocked())<=config_.info.budget_bytes) {wired_+=bytes;ok=true;break;}
            }
            bury();
            if(ok)return kIOReturnSuccess;
        } else return kIOReturnNoResources;
    }
}
void GpuDevice::refund(uint64_t bytes)
{
    GpuHeld held(lock_);
    wired_-=bytes;
}
GpuBuffer *GpuDevice::newBuffer(GpuConnection *c)
{
    auto *b=new GpuBuffer;
    if(!b)return nullptr;
    b->owner=c;b->range.owner=c->id;
    GpuHeld held(lock_);
    ++c->references;
    return b;
}
IOReturn GpuDevice::back(GpuBuffer *b)
{
    IOReturn status=b->memory.wired()?kIOReturnSuccess:b->memory.wire();
    if(!status && (status=config_.space->map(&b->range,b->memory,b->access)))b->memory.unwire();
    GpuHeld held(lock_);
    if(status)wired_-=b->memory.bytes();else b->owner->bytes+=b->memory.bytes();
    return status;
}
void GpuDevice::unback(GpuBuffer *b)
{
    config_.space->unmap(&b->range);
    b->memory.unwire();
    GpuHeld held(lock_);
    wired_-=b->memory.bytes();b->owner->bytes-=b->memory.bytes();
}
void GpuDevice::destroy(GpuBuffer *b)
{
    if(b->cpu)config_.services.unmap(b->cpu);
    if(b->range.mapped)unback(b);
    config_.space->release(&b->range);
    b->memory.release();
    {
        GpuHeld held(lock_);
        dropLocked(b->owner);
    }
    delete b;
}
IOReturn GpuDevice::createBo(GpuConnection *c,void *task,const GpuBoCreate &request,GpuBoCreated *out)
{
    *out={};
    if(request.source==GpuBoSurface)
        return request.bytes || request.flags || request.object>UINT32_MAX?kIOReturnBadArgument:
            importSurface(c,task,uint32_t(request.object),out);
    const bool made=request.source==GpuBoNew;
    /* Sparse BOs require SMMU PRR hardware support; fail closed on A735 until verified: 待对照 muyu 实时 FDT/厂商模块核实 */
    if(made && request.flags==GpuBoSparse)return kIOReturnUnsupported;
    const unsigned allowed=made?GpuBoCached|GpuBoNoCpu|GpuBoGpuReadOnly|GpuBoUnbacked:unsigned(GpuBoGpuReadOnly);
    if(request.source>GpuBoPages || request.flags&~allowed || !request.bytes || request.bytes>GpuMemoryMaxBytes ||
        (made?request.object!=0:request.object%GpuPageSize || request.bytes%GpuPageSize))return kIOReturnBadArgument;
    if(lost())return kIOReturnNotResponding;
    /* On 16 KiB XNU (TGran16=1), pageable GpuBoNew descriptors and their user mappings must be
     * whole CPU pages so createMappingInTask() and pmap attributes never cross a neighbor's page. */
    const uint64_t bytes=made?uint64_t(GpuRoundCpuPage(size_t(request.bytes))):pageUp(request.bytes);
    if(!bytes || bytes>GpuMemoryMaxBytes)return kIOReturnBadArgument;
    const bool backed=!(request.flags&GpuBoUnbacked);
    const bool hw_cached=(config_.info.flags&GpuInfoCached)!=0;
    /* When IO-coherent (hw_cached), route GpuBoNoCpu private BOs through WB-IS + VM_WIMG_DEFAULT:
     * GPU snoops CPU zero-fill lines directly (zero pageable_wc_, zero pmap TLBIs, zero dc civac). */
    const bool cached=hw_cached && (!made || (request.flags&(GpuBoCached|GpuBoNoCpu))!=0);
    IOReturn status=backed?charge(bytes,c->render_server):kIOReturnSuccess;
    if(status)return status;
    GpuBuffer *b=newBuffer(c);
    if(!b)status=kIOReturnNoMemory;
    else {
        b->made=made;
        const bool wc_llcc=!cached && config_.space && config_.space->wcLlcc();
        b->access={ArmSmmu4KRead|(request.flags&GpuBoGpuReadOnly?0u:unsigned(ArmSmmu4KWrite)),cached,wc_llcc};
        status=made?b->memory.create(bytes,config_.output_bits,cached,backed):b->memory.importTask(task,request.object,bytes,config_.output_bits);
        if(!status)status=config_.space->reserve(&b->range,bytes,c->render_server?0:RenderAddresses);
    }
    if(status) {
        if(backed)refund(bytes);
    } else if(!backed)b->wanted=b->applied=GpuPurge::Empty;
    else status=back(b);
    if(!status && made && !(request.flags&GpuBoNoCpu) &&
        !(b->cpu=config_.services.map(b->memory.descriptor(),task,cached,&out->cpu)))status=kIOReturnNoMemory;
    if(!status) {
        GpuHeld held(lock_);
        out->iova=b->range.iova;out->bytes=bytes;
        /* Last: a program that guesses the handle may close it from here on. */
        out->handle=c->closed?0:addHandleLocked(c,GpuHandleEntry::Buffer,b);
        if(!out->handle)status=kIOReturnNoResources;
    }
    if(status) {
        if(b)destroy(b);
        bury();
        *out={};
    }
    return status;
}
void GpuDevice::whenIdleLocked(GpuBuffer *b)
{
    GpuConnection *c=b->owner;
    b->after=c->submitted;
    if(b->queued)return;
    b->queued=true;b->next=nullptr;
    *c->idle_last=b;c->idle_last=&b->next;
}
IOReturn GpuDevice::setBoState(GpuConnection *c,const GpuBoState &request,uint32_t *before)
{
    if(request.zero || request.state>GpuBoEmpty)return kIOReturnBadArgument;
    const auto state=GpuPurge(request.state);
    const auto buffer=[&] {
        GpuHandleEntry *e=entryLocked(c,request.handle,1u<<GpuHandleEntry::Buffer);
        return e && e->buffer->made?e->buffer:nullptr;
    };
    uint64_t missing=0,charged=0;                      /* charge() may need pages_ itself */
    IOReturn status;
    do {
        if(missing && (status=charge(missing,c->render_server)))return status;
        charged=missing;missing=0;status=kIOReturnSuccess;
        GpuHeld pages(pages_);                         /* no buffer goes away and no state is applied meanwhile */
        GpuBuffer *b;
        {
            GpuHeld held(lock_);
            b=buffer();
            if(!b)status=kIOReturnBadArgument;
            else if(state==GpuPurge::Keep && b->applied!=GpuPurge::Keep && !charged)missing=b->memory.bytes();
            else {
                *before=uint32_t(b->wanted);
                b->wanted=state;
                if(state!=GpuPurge::Keep && b->applied==GpuPurge::Keep)whenIdleLocked(b);
            }
        }
        if(missing || !b || b->applied==GpuPurge::Keep)continue;
        if(b->memory.purge(state)==GpuPurge::Empty)*before=GpuBoEmpty;
        if(state!=GpuPurge::Keep)b->applied=state;
        else {
            status=back(b);
            charged=0;
            if(status) {b->memory.purge(b->applied);b->wanted=b->applied;}
            else b->applied=GpuPurge::Keep;
        }
    } while(missing);
    if(charged)refund(charged);
    a830CallEnter(sweeper_);
    return status;
}

/* ---- surfaces */

size_t GpuDevice::surfaceBucket(const void *p)
{
    const uint64_t v=uint64_t(uintptr_t(p));
    return size_t((((v>>4)^(v>>16)^(v>>28))*UINT64_C(0x9e3779b97f4a7c15))>>56)&(SurfaceBuckets-1u);
}
GpuSurface *GpuDevice::findSurfaceLocked(const void *surface) const
{
    if(!surface)return nullptr;
    for(GpuSurface *s=surface_buckets_[surfaceBucket(surface)];s;s=s->hash_surface_next)
        if(s->surface==surface)return s;
    return nullptr;
}
GpuSurface *GpuDevice::findSurfaceOrWatchLocked(const void *key) const
{
    if(!key)return nullptr;
    if(GpuSurface *s=findSurfaceLocked(key))return s;
    for(GpuSurface *s=watch_buckets_[surfaceBucket(key)];s;s=s->hash_watch_next)
        if(s->watch==key)return s;
    return nullptr;
}
void GpuDevice::insertSurfaceLocked(GpuSurface *s)
{
    s->next=surfaces_;
    surfaces_=s;
    const size_t sb=surfaceBucket(s->surface);
    s->hash_surface_next=surface_buckets_[sb];
    surface_buckets_[sb]=s;
    if(s->watch) {
        const size_t wb=surfaceBucket(s->watch);
        s->hash_watch_next=watch_buckets_[wb];
        watch_buckets_[wb]=s;
    } else {
        s->hash_watch_next=nullptr;
    }
}
void GpuDevice::unlinkSurfaceLocked(GpuSurface *s,GpuSurface **at)
{
    *at=s->next;
    s->next=nullptr;
    for(GpuSurface **p=&surface_buckets_[surfaceBucket(s->surface)];*p;p=&(*p)->hash_surface_next) {
        if(*p==s) {*p=s->hash_surface_next;break;}
    }
    s->hash_surface_next=nullptr;
    if(s->watch) {
        for(GpuSurface **p=&watch_buckets_[surfaceBucket(s->watch)];*p;p=&(*p)->hash_watch_next) {
            if(*p==s) {*p=s->hash_watch_next;break;}
        }
        s->hash_watch_next=nullptr;
    }
}

IOReturn GpuDevice::importSurface(GpuConnection *c,void *task,uint32_t id,GpuBoCreated *out)
{
    const GpuServices &services=config_.services;
    void *surface=nullptr;
    IOMemoryDescriptor *memory=nullptr;
    uint64_t offset=0,bytes=0;
    if(!services.surface(task,id,&surface,&memory,&offset,&bytes))return kIOReturnNotFound;
    const uint64_t into=offset%GpuPageSize;
    IOReturn status=kIOReturnSuccess;
    bool hit=false;
    {
        /* Fast path: reuse an already-tracked GpuSurface (cross-process import, duplicate handle,
         * or warm orphan-cache hit) without taking the IOSurface lock in surface_watch(). */
        GpuHeld held(lock_);
        GpuSurface *s=findSurfaceLocked(surface);
        if(s) {
            hit=true;
            if(!s->surface_id && id)s->surface_id=id;
            ++s->handles;
            s->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
            s->last_use_seq=++surface_use_seq_;
            askLocked(s,c->render_server,false);
            out->handle=c->closed?0:addHandleLocked(c,GpuHandleEntry::Surface,s);
            out->iova=s->range.iova+into;out->bytes=bytes;
            if(!out->handle) {--s->handles;status=kIOReturnNoResources;}
        }
    }
    if(hit) {
        services.surface_done(surface,nullptr);
        if(status)a830CallEnter(sweeper_);
        return status;
    }
    void *const watch=services.surface_watch(surface);  /* the surface's own for this device, however often it is imported */
    if(!watch) {services.surface_done(surface,nullptr);return kIOReturnNoMemory;}
    {
        GpuHeld held(lock_);
        GpuSurface *s=findSurfaceLocked(surface);
        if(!s && !(s=new GpuSurface))status=kIOReturnNoMemory;
        if(!status && !s->surface) {
            status=s->memory.import(memory,offset-into,pageUp(into+bytes),config_.output_bits);
            if(!status)status=config_.space->reserve(&s->range,s->memory.bytes(),c->render_server?0:RenderAddresses);
            if(status) {s->memory.release();delete s;}
            else {
                s->surface=surface;s->watch=watch;s->surface_id=id;surface=nullptr;
                s->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
                insertSurfaceLocked(s);
            }
        }
        if(!status) {
            if(!s->surface_id && id)s->surface_id=id;
            ++s->handles;
            s->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
            s->last_use_seq=++surface_use_seq_;
            askLocked(s,c->render_server,false);       /* it is about to be used */
            out->handle=c->closed?0:addHandleLocked(c,GpuHandleEntry::Surface,s);
            out->iova=s->range.iova+into;out->bytes=bytes;
            if(!out->handle) {--s->handles;status=kIOReturnNoResources;}
        }
    }
    if(surface)services.surface_done(surface,watch);
    if(status)a830CallEnter(sweeper_);
    return status;
}
/* workers_ are their threads: wiring large surfaces takes milliseconds, most of them for zeroing pages,
 * so pinning runs across up to NumWorkers concurrent worker calls with urgent/render-server priority. */
void GpuDevice::wakeWorkerLocked()
{
    for(unsigned i=0;i<NumWorkers;++i) {
        if(!(worker_busy_&(1u<<i))) {
            worker_busy_|=1u<<i;
            a830CallEnter(workers_[i]);
            return;
        }
    }
    a830CallEnter(workers_[0]);
}
void GpuDevice::askLocked(GpuSurface *s,bool render_server,bool urgent)
{
    if(s->pages==GpuSurfacePages::Wired)return;
    s->for_render_server|=render_server;
    const bool high_prio=render_server || urgent;
    if(s->pages==GpuSurfacePages::Leaving) {
        s->want_pin=true;
        return;
    }
    if(s->pages==GpuSurfacePages::Asked) {
        /* Promote a render-server or job-blocking surface ahead of speculative imports still in asked_. */
        if(high_prio && asked_ && asked_!=s) {
            for(GpuSurface **at=&asked_->next_asked;*at;at=&(*at)->next_asked) {
                if(*at==s) {
                    *at=s->next_asked;
                    if(!*at)asked_last_=at;
                    s->next_asked=asked_;
                    asked_=s;
                    break;
                }
            }
        }
        return;
    }
    s->pages=GpuSurfacePages::Asked;++s->jobs;
    s->want_pin=false;
    s->asked=a830Now();
    if(high_prio) {
        s->next_asked=asked_;
        if(!asked_)asked_last_=&s->next_asked;
        asked_=s;
    } else {
        s->next_asked=nullptr;
        *asked_last_=s;asked_last_=&s->next_asked;
    }
    wakeWorkerLocked();
}
void GpuDevice::workCall(void *param,void *)
{
    auto *slot=static_cast<WorkerSlot *>(param);
    slot->device->work(slot->index);
}
void GpuDevice::work(unsigned slot)
{
    for(;;) {
        GpuSurface *s=nullptr;
        bool render_server=false;
        bool skipped_dead=false;
        uint64_t lock_wait_abs=0;
        {
            const uint64_t lw0=a830Now();
            GpuHeld held(lock_);
            lock_wait_abs+=a830Now()-lw0;
            if(!(s=asked_)) {
                worker_busy_&=~(1u<<slot);
                break;
            }
            if(!(asked_=s->next_asked))asked_last_=&asked_;
            s->next_asked=nullptr;
            if(!s->handles && s->jobs==1) {
                /* Closed before pinning began and no job references it: skip wiring a dead surface. */
                s->pages=GpuSurfacePages::Cold;
                s->for_render_server=false;
                s->want_pin=false;
                s->jobs=0;
                s->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
                skipped_dead=true;
            } else render_server=s->for_render_server;
        }
        if(skipped_dead) {a830CallEnter(sweeper_);continue;}
        const uint64_t ch0=a830Now();
        IOReturn status=charge(s->memory.bytes(),render_server);
        lock_wait_abs+=a830Now()-ch0;
        if(!status && (status=pin(s,&lock_wait_abs)))refund(s->memory.bytes());
        bool unblocked=false;
        bool need_sweep=false;
        {
            const uint64_t lw1=a830Now();
            GpuHeld held(lock_);
            lock_wait_abs+=a830Now()-lw1;
            s->pages=status?GpuSurfacePages::Cold:GpuSurfacePages::Wired;
            s->for_render_server=false;
            if(!status) {
                surface_bytes_+=s->memory.bytes();
                if(s->pinned_once) {
                    __atomic_fetch_add(&pin_stats_.repin_same_ptr,1ull,__ATOMIC_RELAXED);
                } else {
                    s->pinned_once=true;
                    if(seen_surface_ids_.see(s->surface_id))
                        __atomic_fetch_add(&pin_stats_.repin_same_id,1ull,__ATOMIC_RELAXED);
                    else
                        __atomic_fetch_add(&pin_stats_.new_surface_id,1ull,__ATOMIC_RELAXED);
                }
            } else {
                __atomic_fetch_add(&pin_stats_.pin_failures,1ull,__ATOMIC_RELAXED);
            }
            unsigned lost=0;
            if(s->jobs>1) {
                scheduler_.eachPending([&](GpuJob *job) {
                    for(unsigned i=0;i<job->surfaces;++i)if(job->surface()[i]==s) {
                        if(!--job->cold)unblocked=true;
                        if(status) {lost+=!job->skipped;job->skipped=true;unblocked=true;}
                    }
                });
            }
            if(lost) {
                char line[96];
                snprintf(line,sizeof line,"a surface's pages cannot be the GPU's (%#x): skipped %u jobs",unsigned(status),lost);
                config_.services.log(line);
            }
            const auto took=absToUsSat(a830Now()-s->asked);
            if(arrivals_.add(took) && took>arrivals_.longest)arrivals_.longest=took;
            if(!--s->jobs) {
                s->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
                s->last_use_seq=++surface_use_seq_;
                if(!s->handles)need_sweep=true;
            }
        }
        pin_stats_.lock_wait.add(absToUsSat(lock_wait_abs));
        if(need_sweep)a830CallEnter(sweeper_);
        if(unblocked)drive();
    }
    drive();
}
IOReturn GpuDevice::pin(GpuSurface *s,uint64_t *lock_wait_abs)
{
    GpuWireTiming wire_timing{};
    wire_timing.now=a830Now;
    IOReturn status=s->memory.wire(&wire_timing);
    pin_stats_.prepare.add(absToUsSat(wire_timing.prepare_abs));
    if(status) {
        if(wire_timing.segments_abs)pin_stats_.segments.add(absToUsSat(wire_timing.segments_abs));
        return status;
    }
    /* Never map an owner-uncached (WC/NC) IOSurface as WB-IS, and gate WB-IS surface mapping on
     * config_.surface_coherent (muyu-gpu-surface-coherent=1 && coherenceProbe() passed). */
    const uint64_t cache0=a830Now();
    s->owner_uncached=GpuPagesUncached(s->memory.spans(),s->memory.spanCount());
    s->cached=config_.surface_coherent && !s->owner_uncached;
    if(!s->cached && !s->owner_uncached)
        (void)GpuCacheMaintainPhysical(s->memory.spans(),s->memory.spanCount(),GpuCacheCleanInvalidate);
    const uint64_t cache_abs=a830Now()-cache0;
    pin_stats_.segments.add(absToUsSat(wire_timing.segments_abs+cache_abs));

    const bool wc_llcc=!s->cached && config_.space && config_.space->wcLlcc();
    const GpuAccess access={ArmSmmu4KRead|ArmSmmu4KWrite,s->cached,wc_llcc};
    GpuMapStats map_stats{};
    map_stats.now=a830Now;
    status=config_.space->map(&s->range,s->memory,access,&map_stats);
    if(lock_wait_abs)*lock_wait_abs+=map_stats.lock_wait_abs;
    pin_stats_.map.add(absToUsSat(map_stats.map_abs));
    if(status) {
        s->memory.unwire();
        return status;
    }
    __atomic_fetch_add(&pin_stats_.pages_4k,map_stats.pages_4k,__ATOMIC_RELAXED);
    __atomic_fetch_add(&pin_stats_.blocks_64k,map_stats.blocks_64k,__ATOMIC_RELAXED);
    __atomic_fetch_add(&pin_stats_.blocks_2m,map_stats.blocks_2m,__ATOMIC_RELAXED);
    return status;
}
void GpuDevice::pinStats(GpuPinStatsSnapshot *out) const
{
    if(!out)return;
    const auto loadPhase=[](const GpuPinPhaseStats &src)->GpuPinPhaseSnapshot {
        GpuPinPhaseSnapshot dst{};
        dst.total_us=__atomic_load_n(&src.total_us,__ATOMIC_RELAXED);
        dst.count=__atomic_load_n(&src.count,__ATOMIC_RELAXED);
        dst.ms1_5=__atomic_load_n(&src.ms1_5,__ATOMIC_RELAXED);
        dst.ms5_plus=__atomic_load_n(&src.ms5_plus,__ATOMIC_RELAXED);
        dst.max_us=__atomic_load_n(&src.max_us,__ATOMIC_RELAXED);
        return dst;
    };
    out->new_surface_id=__atomic_load_n(&pin_stats_.new_surface_id,__ATOMIC_RELAXED);
    out->repin_same_id=__atomic_load_n(&pin_stats_.repin_same_id,__ATOMIC_RELAXED);
    out->repin_same_ptr=__atomic_load_n(&pin_stats_.repin_same_ptr,__ATOMIC_RELAXED);
    out->pin_failures=__atomic_load_n(&pin_stats_.pin_failures,__ATOMIC_RELAXED);
    out->lock_wait=loadPhase(pin_stats_.lock_wait);
    out->prepare=loadPhase(pin_stats_.prepare);
    out->segments=loadPhase(pin_stats_.segments);
    out->map=loadPhase(pin_stats_.map);
    out->pages_4k=__atomic_load_n(&pin_stats_.pages_4k,__ATOMIC_RELAXED);
    out->blocks_64k=__atomic_load_n(&pin_stats_.blocks_64k,__ATOMIC_RELAXED);
    out->blocks_2m=__atomic_load_n(&pin_stats_.blocks_2m,__ATOMIC_RELAXED);
}
void GpuDevice::unpin(GpuSurface *s)
{
    config_.space->unmap(&s->range);
    s->memory.unwire();
    s->memory.settlePurge();
    GpuHeld held(lock_);
    wired_-=s->memory.bytes();surface_bytes_-=s->memory.bytes();
}
void GpuDevice::destroy(GpuSurface *s)
{
    if(s->range.mapped)unpin(s);
    config_.space->release(&s->range);
    s->memory.release();
    if(s->written.timeline)s->written.timeline->release();
    config_.services.surface_done(s->surface,s->watch);
    delete s;
}
IOReturn GpuDevice::waitMoment(const GpuMoment &moment,uint64_t deadline,GpuRun *run)
{
    const IOReturn status=sleep(&moment.timeline->waiting,nullptr,deadline,[&] {return moment.timeline->reached()>=moment.value;});
    GpuRun last;
    if(!status && scheduler_.ran(moment,&last) && last.done>run->done)*run=last;
    return status;
}
IOReturn GpuDevice::waitSurface(const void *surface,uint64_t deadline,GpuRun *run)
{
    GpuMoment written;
    GpuSurface *held_surface=nullptr;
    {
        GpuHeld held(lock_);
        GpuSurface *s=findSurfaceOrWatchLocked(surface);
        if(!s || !s->written.timeline)return kIOReturnSuccess;
        written=s->written;written.timeline->retain();
        if(!config_.surface_coherent) {
            ++s->jobs;
            held_surface=s;
        }
    }
    const IOReturn status=waitMoment(written,deadline,run);
    written.timeline->release();
    if(held_surface) {
        bool need_inv=false;
        if(!status) {
            GpuHeld held(lock_);
            need_inv=held_surface->pages==GpuSurfacePages::Wired &&
                !held_surface->cached && !held_surface->owner_uncached &&
                held_surface->memory.wired() && held_surface->memory.spans() && held_surface->memory.spanCount();
        }
        if(need_inv) {
            (void)GpuCacheMaintainPhysical(held_surface->memory.spans(),held_surface->memory.spanCount(),GpuCacheInvalidate);
        }
        GpuHeld held(lock_);
        if(!--held_surface->jobs) {
            held_surface->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
            held_surface->last_use_seq=++surface_use_seq_;
        }
    }
    return status;
}

/* ---- giving back */

/* One buffer or surface; false when nothing is left. A program that waits for pages_ gets its turn in between. */
bool GpuDevice::giveBack(bool reclaim)
{
    GpuHeld pages(pages_);
    GpuBuffer *b=nullptr;
    GpuSurface *gone=nullptr,*cold=nullptr;
    {
        GpuHeld held(lock_);
        for(GpuConnection *c=connections_;c && !b;c=c->next)if(c->idle && c->idle->after<=doneUpTo(c)) {
            b=c->idle;
            c->idle=b->next;
            if(!c->idle)c->idle_last=&c->idle;
            b->queued=false;
        }
        if(!b) {
            const uint32_t now_ticks=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
            const bool open_conns=hasOpenConnectionLocked();
            const bool pressure=underPressureLocked();
            const uint64_t orphan_cap=orphanSurfaceCap();
            uint32_t wired_orphans=0;
            uint64_t wired_orphan_bytes=0;
            GpuSurface **oldest_orphan_at=nullptr;
            uint32_t oldest_orphan_age=0;
            uint64_t oldest_orphan_seq=UINT64_MAX;
            GpuSurface *oldest_wired=nullptr;
            uint32_t oldest_wired_age=0;
            uint64_t oldest_wired_seq=UINT64_MAX;

            for(GpuSurface **at=&surfaces_;*at;at=&(*at)->next) {
                GpuSurface *s=*at;
                if(s->jobs)continue;
                const uint32_t age=now_ticks-s->idle_since;
                if(!s->handles) {
                    if(reclaim || !open_conns || s->pages!=GpuSurfacePages::Wired || pressure || age>=OrphanTicks) {
                        gone=s;unlinkSurfaceLocked(s,at);break;
                    }
                    ++wired_orphans;
                    wired_orphan_bytes+=s->memory.bytes();
                    if(!oldest_orphan_at || age>oldest_orphan_age || (age==oldest_orphan_age && s->last_use_seq<=oldest_orphan_seq)) {
                        oldest_orphan_at=at;
                        oldest_orphan_age=age;
                        oldest_orphan_seq=s->last_use_seq;
                    }
                    continue;
                }
                if(s->pages==GpuSurfacePages::Wired) {
                    if(!oldest_wired || age>oldest_wired_age || (age==oldest_wired_age && s->last_use_seq<=oldest_wired_seq)) {
                        oldest_wired=s;
                        oldest_wired_age=age;
                        oldest_wired_seq=s->last_use_seq;
                    }
                }
            }
            if(!gone && oldest_orphan_at && (wired_orphans>OrphanMaxCount || wired_orphan_bytes>orphan_cap)) {
                gone=*oldest_orphan_at;
                unlinkSurfaceLocked(gone,oldest_orphan_at);
            }
            if(!gone && oldest_wired) {
                const uint32_t idle_limit=(pressure || surface_bytes_>softSurfaceCapLocked())?IdleTicksPressure:IdleTicksHot;
                if(reclaim || oldest_wired_age>=idle_limit) {
                    cold=oldest_wired;
                    cold->pages=GpuSurfacePages::Leaving;
                    cold->jobs=1;
                }
            }
        }
    }
    if(b) {
        if(b->closed)destroy(b);
        else if(b->wanted!=GpuPurge::Keep && b->applied==GpuPurge::Keep) {
            /* Always restore default pmap attributes before returning purgeable pages to XNU VM. */
            unback(b);
            b->memory.purge(b->wanted);
            b->applied=b->wanted;
        }
    } else if(gone)destroy(gone);
    else if(cold) {
        unpin(cold);
        GpuHeld held(lock_);
        cold->pages=GpuSurfacePages::Cold;
        const bool need_repin=cold->want_pin;
        cold->want_pin=false;
        if(--cold->jobs || need_repin)askLocked(cold,cold->for_render_server,cold->jobs>0);   /* a job or import came meanwhile */
        else cold->idle_since=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
    }
    return b || gone || cold;
}
void GpuDevice::sweep(bool reclaim)
{
    while(giveBack(reclaim)) {}
    bury();
}
void GpuDevice::tick()
{
    if(!started_)return;
    __atomic_fetch_add(&ticks_,1,__ATOMIC_RELAXED);
    a830CallEnter(sweeper_);
}
void GpuDevice::probe()
{
    const uint32_t tick=__atomic_load_n(&ticks_,__ATOMIC_RELAXED);
    if(tick==probed_)return;
    probed_=tick;
    const GpuServices &services=config_.services;
    if(!scheduler_.running() || services.acquire(services.context))return;
    bool well;
    {
        GpuHeld held(lock_);
        well=scheduler_.tick();
    }
    services.release(services.context);
    if(!well)services.ring_failed(services.context);
}
void GpuDevice::sweepCall(void *self,void *)
{
    auto *device=static_cast<GpuDevice *>(self);
    if(device->scheduler_.complete())device->retired();
    device->probe();
    device->sweep();
    if(device->config_.space)
        (void)device->config_.space->trimTables(GpuSpace::TrimBudgetUs,[]() -> uint64_t {return a830AbsToNs(a830Now());});
}
