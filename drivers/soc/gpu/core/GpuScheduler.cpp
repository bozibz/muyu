/* SPDX-License-Identifier: MIT */
#include "GpuDevice.h"
#include "AdrenoPM4.h"
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
#include "MuyuGpuFrameTrace.h"
#endif

static bool passed(uint32_t fence,uint32_t seq) {return int32_t(fence-seq)>=0;}

static uint64_t ownerUsed(const GpuConnection *owner)
{
    return owner?__atomic_load_n(&owner->used,__ATOMIC_RELAXED):0ull;
}

static uint64_t ownerServed(const GpuConnection *owner)
{
    return owner?__atomic_load_n(&owner->served,__ATOMIC_RELAXED):0ull;
}

bool GpuScheduler::init(NativeAdrenoRing *high,NativeAdrenoRing *low,const GpuPreemptOps *preempt)
{
    NativeAdrenoRing *rings[2]={high,low};
    return init(rings,low?2u:1u,preempt);
}

bool GpuScheduler::init(NativeAdrenoRing *const *rings,unsigned count,const GpuPreemptOps *preempt)
{
    if(!rings || !count || count>MaxLanes || !rings[0])return false;
    for(unsigned i=0;i<count;++i)if(!rings[i])return false;
    for(unsigned i=0;i<MaxLanes;++i) {
        lanes_[i].ring=nullptr;
        (void)lanes_[i].running.take();
        __atomic_store_n(&lanes_[i].owner,static_cast<const GpuConnection *>(nullptr),__ATOMIC_RELEASE);
        lanes_[i].busy_since=0;
        lanes_[i].job_since=0;
        lanes_[i].seen=0;
        lanes_[i].ticked=0;
        __atomic_store_n(&lanes_[i].jobs,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&lanes_[i].probe_seq,0u,__ATOMIC_RELEASE);
        lanes_[i].probe_at=0;
    }
    lane_count_=count;
    uint32_t start_seq=0;
    for(unsigned i=0;i<count;++i) {
        lanes_[i].ring=rings[i];
        const uint32_t rseq=rings[i]->lastSubmitted();
        if(!i || int32_t(rseq-start_seq)>0)start_seq=rseq;
    }
    preempt_=preempt?*preempt:GpuPreemptOps{};
    __atomic_store_n(&next_seq_,start_seq,__ATOMIC_RELEASE);
    __atomic_store_n(&seen_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&retired_count_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&rest_on_ring_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&desktop_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&desktop_at_,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&fair_least_,a830NsToAbs(FairAheadNs),__ATOMIC_RELEASE);
    placed_=0;
    halted_=false;
    return completion_.init();
}

void GpuScheduler::add(GpuJob *job)
{
    /* Idle catch-up (erhai a0d964f3): when a non-Desktop program wakes up from idle (no jobs currently
     * queued or running in the scheduler), clamp its virtual GPU time up to fair_least_ - FairAheadNs
     * so it starts slightly behind active heavy programs (preempting them promptly) without hoarding
     * unbounded credit from long idle periods. */
    if(job->owner && !job->owner->render_server) {
        if(__atomic_fetch_add(&job->owner->scheduled,1u,__ATOMIC_ACQ_REL)==0u) {
            const uint64_t ahead=a830NsToAbs(FairAheadNs);
            const uint64_t least=__atomic_load_n(&fair_least_,__ATOMIC_ACQUIRE);
            const uint64_t floor=least>ahead?(least-ahead):0ull;
            if(__atomic_load_n(&job->owner->used,__ATOMIC_RELAXED)<floor)
                __atomic_store_n(&job->owner->used,floor,__ATOMIC_RELAXED);
        }
    }
    pending_.add(job);
    if(job->rank==GpuJob::Desktop)__atomic_fetch_add(&desktop_,1u,__ATOMIC_RELEASE);
    if(!multiAppLanes() && job->rank>=GpuJob::Before)hurry(job);
}

bool GpuScheduler::dependsOn(const GpuJob *later,const GpuJob *earlier) const
{
    if(!later || !earlier || later==earlier || later->skipped || earlier->skipped)return false;
    if(earlier->queue==later->queue && earlier->value<later->value)return true;
    for(unsigned i=0;i<later->waits;++i) {
        const GpuMoment &m=const_cast<GpuJob *>(later)->wait()[i];
        if(!m.timeline || m.timeline->reached()>=m.value)continue;
        if(earlier->queue==m.timeline && earlier->value<=m.value)return true;
        /* For explicit event signals, match the first pending job that reaches >= m.value. */
        for(unsigned s=0;s<earlier->signals;++s) {
            const GpuMoment &sig=const_cast<GpuJob *>(earlier)->signal()[s];
            if(sig.timeline!=m.timeline)continue;
            if(sig.value<=m.value)return true;
            /* If earlier signals > m.value, promote it only if no earlier job in pending_ already reaches >= m.value. */
            bool covered=false;
            for(const GpuJob *k=pending_.first;k && k!=earlier;k=k->next) {
                if(k->skipped)continue;
                for(unsigned ks=0;ks<k->signals;++ks) {
                    const GpuMoment &ksig=const_cast<GpuJob *>(k)->signal()[ks];
                    if(ksig.timeline==m.timeline && ksig.value>=m.value) {covered=true;break;}
                }
                if(covered)break;
            }
            if(!covered)return true;
        }
    }
    return false;
}

void GpuScheduler::hurry(GpuJob *target)
{
    if(!target || target->rank<GpuJob::Before)return;
    bool changed=true;
    while(changed) {
        changed=false;
        for(GpuJob *u=pending_.first;u;u=u->next) {
            if(u->rank<GpuJob::Before || u->skipped)continue;
            for(GpuJob *p=pending_.first;p;p=p->next) {
                if(p==u || p->rank>=GpuJob::Before || p->skipped)continue;
                if(dependsOn(u,p)) {
                    p->rank=GpuJob::Before;
                    changed=true;
                }
            }
        }
    }
}

bool GpuScheduler::desktopBusy() const
{
    return __atomic_load_n(&desktop_,__ATOMIC_ACQUIRE)!=0u;
}

bool GpuScheduler::desktopActive(uint64_t now) const
{
    if(desktopBusy())return true;
    const uint64_t at=__atomic_load_n(&desktop_at_,__ATOMIC_RELAXED);
    return at!=0 && now>=at && a830AbsToNs(now-at)<DesktopNs;
}

unsigned GpuScheduler::restDepth(uint64_t now) const
{
    if(desktopBusy())return 1u;
    if(desktopActive(now))return unsigned(RingDepth);
    return dual()?unsigned(RestIdleDepth):unsigned(RingDepth);
}

/* Single-lane-per-owner invariant (erhai a0d964f3): a program's jobs must never be in flight on two
 * different rings simultaneously, or one could preempt the other and corrupt Turnip's single per-device
 * visibility stream. */
bool GpuScheduler::ownerOnOtherLane(const GpuConnection *owner,unsigned target_lane) const
{
    if(!owner || lane_count_<=1u)return false;
    for(unsigned l=0;l<lane_count_;++l) {
        if(l!=target_lane && __atomic_load_n(&owner->on_lane[l],__ATOMIC_ACQUIRE)!=0u)return true;
    }
    return false;
}

bool GpuScheduler::depsReady(GpuJob *job,uint8_t lane) const
{
    const GpuTimeline &queue=*job->queue;
    if(__atomic_load_n(&job->marking,__ATOMIC_ACQUIRE) || (job->cold && !job->skipped))return false;
    const uint64_t prev=job->value-1u;
    if(queue.promisedAny()!=prev || !queue.promisedOn(prev,lane))return false;
    if(ownerOnOtherLane(job->owner,lane))return false;
    for(unsigned i=0;i<job->waitCount();++i) {
        const GpuMoment &moment=job->wait()[i];
        if(!moment.timeline)continue;
        if(!moment.timeline->promisedOn(moment.value,lane))return false;
    }
    return true;
}

bool GpuScheduler::runnable(GpuJob *job,uint8_t lane,uint64_t now) const
{
    if(!depsReady(job,lane))return false;
    const GpuTimeline &queue=*job->queue;
    if(job->rank==GpuJob::Rest) {
        const unsigned depth=restDepth(now);
        if(__atomic_load_n(&queue.on_ring,__ATOMIC_RELAXED)>=depth)return false;
        if(desktopActive(now) && __atomic_load_n(&rest_on_ring_,__ATOMIC_ACQUIRE)>=depth)return false;
        return true;
    }
    return __atomic_load_n(&queue.on_ring,__ATOMIC_RELAXED)<unsigned(RingDepth);
}

/* Multi-app-ring (N >= 3) lane assignment matching erhai a0d964f3:
 * Desktop uses lane 0; every other program owns at most one app lane (1..lane_count_-1) at a time
 * so its own jobs never interrupt each other. */
unsigned GpuScheduler::laneForMulti(GpuJob *job) const
{
    if(__atomic_load_n(&job->marking,__ATOMIC_ACQUIRE) || (job->cold && !job->skipped))return NotYet;
    unsigned lane=(job->rank==GpuJob::Desktop)?unsigned(Desktop):1u;
    {
        /* Hold completion_ so (depth, owner) is observed atomically against IRQ-context finish(). */
        GpuHeld held(const_cast<GpuSpin &>(completion_));
        if(job->rank!=GpuJob::Desktop) {
            if(!job->owner) {
                lane=Low;
            } else {
                while(lane<lane_count_ && !(lanes_[lane].depth() && lanes_[lane].currentOwner()==job->owner))++lane;
                if(lane>=lane_count_)lane=FreeLane;
            }
        }
        if(lane!=FreeLane && lanes_[lane].depth()>=RingDepth)return NotYet;
    }
    const GpuTimeline &queue=*job->queue;
    const uint64_t prev=job->value-1u;
    if(queue.promisedAny()!=prev)return NotYet;
    const auto met=[&](const GpuMoment &moment) {
        return !moment.timeline || moment.timeline->reached()>=moment.value ||
            (lane!=FreeLane && moment.timeline->promised[lane]>=moment.value);
    };
    if(!met({job->queue,prev}))return NotYet;
    for(unsigned i=0;i<job->waitCount();++i)if(!met(job->wait()[i]))return NotYet;
    return lane;
}

/* Prefer the currently loaded app ring if free (no CP switch needed), else the first idle app ring. */
unsigned GpuScheduler::pickFreeAppLane() const
{
    unsigned cur=preempt_.current_lane?preempt_.current_lane(preempt_.context):0u;
    if(cur>=1u && cur<lane_count_ && !lanes_[cur].depth() && !__atomic_load_n(&lanes_[cur].probe_seq,__ATOMIC_ACQUIRE))
        return cur;
    for(unsigned l=1u;l<lane_count_;++l) {
        if(!lanes_[l].depth() && !__atomic_load_n(&lanes_[l].probe_seq,__ATOMIC_ACQUIRE))return l;
    }
    return NotYet;
}

/* Virtual GPU time of owner including any currently running head job elapsed time. */
uint64_t GpuScheduler::effectiveUsed(const GpuConnection *owner,uint64_t now) const
{
    if(!owner)return 0ull;
    uint64_t u=__atomic_load_n(&owner->used,__ATOMIC_RELAXED);
    GpuHeld held(const_cast<GpuSpin &>(completion_));
    for(unsigned l=0;l<lane_count_;++l) {
        const GpuJob *head=lanes_[l].running.first;
        if(head && head->owner==owner && !head->skipped && !owner->render_server) {
            if(preempt_.lane_used) {
                const uint64_t lu=preempt_.lane_used(preempt_.context,l);
                if(lu>u)u=lu;
            } else if(lanes_[l].job_since && now>lanes_[l].job_since) {
                u+=(now-lanes_[l].job_since);
            }
        }
    }
    return u;
}

/* Advances fair_least_ monotonically to the minimum virtual GPU time across all currently active
 * non-Desktop programs (on rings or waiting in pending_). */
void GpuScheduler::advanceFairLeast(uint64_t now)
{
    bool any=false;
    uint64_t least=UINT64_MAX;
    const auto consider=[&](const GpuConnection *owner) {
        if(!owner || owner->render_server)return;
        const uint64_t u=effectiveUsed(owner,now);
        if(!any || u<least) {least=u;any=true;}
    };
    for(const GpuJob *job=pending_.first;job;job=job->next) {
        if(!job->skipped && job->rank!=GpuJob::Desktop)consider(job->owner);
    }
    {
        GpuHeld held(completion_);
        for(unsigned l=0;l<lane_count_;++l) {
            for(const GpuJob *job=lanes_[l].running.first;job;job=job->next) {
                if(!job->skipped && job->owner && !job->owner->render_server) {
                    uint64_t u=__atomic_load_n(&job->owner->used,__ATOMIC_RELAXED);
                    if(job==lanes_[l].running.first) {
                        if(preempt_.lane_used) {
                            const uint64_t lu=preempt_.lane_used(preempt_.context,l);
                            if(lu>u)u=lu;
                        } else if(lanes_[l].job_since && now>lanes_[l].job_since) {
                            u+=(now-lanes_[l].job_since);
                        }
                    }
                    if(!any || u<least) {least=u;any=true;}
                }
            }
        }
    }
    if(!any)return;
    uint64_t prev=__atomic_load_n(&fair_least_,__ATOMIC_RELAXED);
    while(least>prev && !__atomic_compare_exchange_n(&fair_least_,&prev,least,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {}
}

/* 4 ms lead cap in 1/2-ring shared-Rest mode: when the Rest lane is already busy (work-conserving),
 * throttle a heavy Rest owner that is >= FairAheadNs (4 ms) ahead of another Rest owner who still has
 * active work on the lane or dependency-ready work in pending_. Guarantees a heavy background client
 * cannot stuff the shared Low ring ahead of an interactive client's queued jobs while remaining
 * deadlock-free (never throttles when the ring is empty or when the other client is blocked on deps). */
bool GpuScheduler::restLeadCapped(const GpuJob *job,uint8_t lane,uint64_t now) const
{
    if(!job->owner || job->owner->render_server || !lanes_[lane].depth())return false;
    const uint64_t ahead=a830NsToAbs(FairAheadNs);
    const uint64_t mine=effectiveUsed(job->owner,now);
    /* Check any other Rest owner currently running on this lane. */
    {
        GpuHeld held(const_cast<GpuSpin &>(completion_));
        for(const GpuJob *r=lanes_[lane].running.first;r;r=r->next) {
            if(!r->owner || r->owner==job->owner || r->owner->render_server || r->skipped)continue;
            uint64_t theirs=__atomic_load_n(&r->owner->used,__ATOMIC_RELAXED);
            if(r==lanes_[lane].running.first && lanes_[lane].job_since && now>lanes_[lane].job_since)
                theirs+=(now-lanes_[lane].job_since);
            if(mine>theirs && (mine-theirs)>=ahead)return true;
        }
    }
    /* Check any other Rest owner with a dependency-ready pending job targeting this lane. */
    for(GpuJob *p=pending_.first;p;p=p->next) {
        if(!p->owner || p->owner==job->owner || p->owner->render_server || p->rank!=GpuJob::Rest)continue;
        if(!depsReady(p,lane))continue;
        const uint64_t theirs=effectiveUsed(p->owner,now);
        if(mine>theirs && (mine-theirs)>=ahead)return true;
    }
    return false;
}

IOReturn GpuScheduler::callPreemptTurn()
{
    if(!dual())return kIOReturnSuccess;
    if(preempt_.turn_lanes)return preempt_.turn_lanes(preempt_.context,busyMask());
    if(preempt_.turn)return preempt_.turn(preempt_.context,laneBusy(High),laneBusy(Low));
    return kIOReturnSuccess;
}

IOReturn GpuScheduler::emit(GpuJob *job,uint8_t lane)
{
    NativeAdrenoRing *const ring=lanes_[lane].ring;
    if(!ring)return kIOReturnNotReady;
    size_t count=0;
    /* Emit all IBs of a submission contiguously without injecting CP_THREAD_CONTROL(BOTH) or
     * CP_CONTEXT_SWITCH_YIELD between Turnip tu_cs chunks. Turnip splits a single command buffer
     * across multiple GpuIb entries while holding BR-only/BV thread state and live GMEM/register
     * state inside RM6_IB1LIST_START..END: injecting CP_THREAD_CONTROL(BOTH) turns BV on mid-BR
     * chunk (causing BV/BR deadlocks and 0x880 null-base faults), and mid-job yielding under
     * SKIP_SAVE_RESTORE=1 discards register state across Ring 0 switches. Hardware L1 preemption
     * handles safe bin boundaries and NativeAdrenoRing::emitFramedFence() emits the single
     * submission-boundary CP_CONTEXT_SWITCH_YIELD after RM6_IB1LIST_END (0x100).
     * GpuIbBegins (erhai 5da7f91f) is accepted by GpuDevice::resolveLocked() for ABI alignment;
     * inter-CB Low-ring yield insertion on A735 remains gated off until live verification
     * (待对照 muyu 实时 FDT/厂商模块核实). */
    for(unsigned i=0;!job->skipped && i<job->ibs;++i) {
        const GpuIb &ib=job->ib()[i];
        AdrenoPM4Type7(GPU_PM4_CP_INDIRECT_BUFFER,3,&words_[count++]);
        words_[count++]=uint32_t(ib.iova);words_[count++]=uint32_t(ib.iova>>32);words_[count++]=ib.dwords;
    }
    if(!count) {AdrenoPM4Type7(GPU_PM4_CP_NOP,1,&words_[count++]);words_[count++]=0;}
    ring->useContext(job->context);
    IOReturn status=kIOReturnSuccess;
    if(dual()) {
        uint32_t next=__atomic_load_n(&next_seq_,__ATOMIC_RELAXED)+1u;
        if(!next)next=1u;
        status=ring->submitFramed(words_,count,next,&job->seq);
    } else {
        status=ring->submitFramed(words_,count,&job->seq);
    }
    if(status)return status;
    __atomic_store_n(&next_seq_,job->seq,__ATOMIC_RELEASE);
    job->lane=lane;
    if(job->value>job->queue->promised[lane])job->queue->promised[lane]=job->value;
    for(unsigned i=0;i<job->signals;++i) {
        const GpuMoment &moment=job->signal()[i];
        if(moment.value>moment.timeline->promised[lane])moment.timeline->promised[lane]=moment.value;
    }
    __atomic_fetch_add(&job->queue->on_ring,1,__ATOMIC_RELAXED);
    if(job->rank==GpuJob::Rest)__atomic_fetch_add(&rest_on_ring_,1u,__ATOMIC_RELEASE);
    const uint64_t turn_no=++placed_;
    job->queue->served=turn_no;
    if(job->owner) {
        __atomic_store_n(&job->owner->served,turn_no,__ATOMIC_RELAXED);
        __atomic_fetch_add(&job->owner->on_lane[lane],1u,__ATOMIC_RELEASE);
    }
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
    MUYU_GPU_TRACE(kErhaiTraceGpuSubmit,job->seq,uint32_t(job->pid),job->context);
#endif
    {
        GpuHeld held(completion_);
        RingLane &l=lanes_[lane];
        if(job->owner || !l.running.first)
            __atomic_store_n(&l.owner,job->owner,__ATOMIC_RELEASE);
        if(!l.running.first) {
            const uint64_t now=a830Now();
            l.busy_since=now;
            l.job_since=now;
        }
        l.running.add(job);
        __atomic_fetch_add(&l.jobs,1u,__ATOMIC_RELEASE);
    }
    return kIOReturnSuccess;
}

IOReturn GpuScheduler::place(bool *placed)
{
    *placed=false;
    if(halted_)return kIOReturnSuccess;
    if(!pending_.first) {
        complete();
        return dual()?callPreemptTurn():kIOReturnSuccess;
    }

    /* Stack snapshot of each lane's {owner, used, depth, rest_owners} captured once under
     * completion_ at the top of place(), refreshing only the emitted lane after emit().
     * Keeps IOSimpleLock acquisitions for scheduling scans at O(1) instead of O(N^2).
     * Concurrency invariant: only complete()/finish() run concurrently under completion_, and
     * they only pop jobs / advance owner->used / decrement depth; caller's lock serializes
     * GpuConnection lifetime and emit(). Snapshot depth is therefore a safe upper bound. */
    struct LaneSnap {
        enum : unsigned {MaxOwners=8u};
        struct OwnerUsed {
            const GpuConnection *owner=nullptr;
            uint64_t used=0;
        };
        const GpuConnection *owner=nullptr;
        const GpuConnection *head_owner=nullptr;
        uint64_t used=0;
        uint32_t depth=0;
        OwnerUsed rest_owners[MaxOwners]{};
        unsigned rest_count=0;
        bool rest_overflow=false;
    };
    const uint64_t now=a830Now();
    const auto fillLaneSnap=[&](unsigned l,LaneSnap &out) {
        out={};
        const RingLane &lane=lanes_[l];
        out.owner=__atomic_load_n(&lane.owner,__ATOMIC_ACQUIRE);
        out.depth=__atomic_load_n(&lane.jobs,__ATOMIC_ACQUIRE);
        const GpuJob *head=lane.running.first;
        if(head && head->owner && !head->skipped && !head->owner->render_server) {
            out.head_owner=head->owner;
            uint64_t u=__atomic_load_n(&head->owner->used,__ATOMIC_RELAXED);
            if(preempt_.lane_used) {
                const uint64_t lu=preempt_.lane_used(preempt_.context,l);
                if(lu>u)u=lu;
            } else if(lane.job_since && now>lane.job_since) {
                u+=(now-lane.job_since);
            }
            out.used=u;
        }
        for(const GpuJob *r=head;r;r=r->next) {
            if(!r->owner || r->owner->render_server || r->skipped)continue;
            uint64_t ru=(r==head)?out.used:__atomic_load_n(&r->owner->used,__ATOMIC_RELAXED);
            bool seen=false;
            for(unsigned k=0;k<out.rest_count;++k) {
                if(out.rest_owners[k].owner==r->owner) {
                    if(ru>out.rest_owners[k].used)out.rest_owners[k].used=ru;
                    seen=true;
                    break;
                }
            }
            if(!seen) {
                if(out.rest_count<LaneSnap::MaxOwners)
                    out.rest_owners[out.rest_count++]={r->owner,ru};
                else
                    out.rest_overflow=true;
            }
        }
    };
    LaneSnap snap[MaxLanes]{};
    {
        GpuHeld held(completion_);
        for(unsigned l=0;l<lane_count_;++l)fillLaneSnap(l,snap[l]);
    }
    const auto refreshLane=[&](unsigned l) {
        if(l>=lane_count_)return;
        GpuHeld held(completion_);
        fillLaneSnap(l,snap[l]);
    };
    const auto snapEffectiveUsed=[&](const GpuConnection *owner) -> uint64_t {
        if(!owner)return 0ull;
        uint64_t u=__atomic_load_n(&owner->used,__ATOMIC_RELAXED);
        for(unsigned l=0;l<lane_count_;++l) {
            if(snap[l].head_owner==owner && snap[l].used>u)
                u=snap[l].used;
        }
        return u;
    };
    const auto snapAdvanceFairLeast=[&]() {
        bool any=false;
        uint64_t least=UINT64_MAX;
        const auto consider=[&](uint64_t u) {
            if(!any || u<least) {least=u;any=true;}
        };
        for(const GpuJob *job=pending_.first;job;job=job->next) {
            if(!job->skipped && job->rank!=GpuJob::Desktop && job->owner && !job->owner->render_server)
                consider(snapEffectiveUsed(job->owner));
        }
        for(unsigned l=0;l<lane_count_;++l) {
            for(unsigned k=0;k<snap[l].rest_count;++k)consider(snap[l].rest_owners[k].used);
            if(snap[l].rest_overflow) {
                GpuHeld held(completion_);
                for(const GpuJob *r=lanes_[l].running.first;r;r=r->next) {
                    if(!r->skipped && r->owner && !r->owner->render_server) {
                        uint64_t u=__atomic_load_n(&r->owner->used,__ATOMIC_RELAXED);
                        if(r==lanes_[l].running.first) {
                            if(preempt_.lane_used) {
                                const uint64_t lu=preempt_.lane_used(preempt_.context,l);
                                if(lu>u)u=lu;
                            } else if(lanes_[l].job_since && now>lanes_[l].job_since) {
                                u+=(now-lanes_[l].job_since);
                            }
                        }
                        consider(u);
                    }
                }
            }
        }
        if(!any)return;
        uint64_t prev=__atomic_load_n(&fair_least_,__ATOMIC_RELAXED);
        while(least>prev && !__atomic_compare_exchange_n(&fair_least_,&prev,least,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {}
    };
    const auto snapLaneForMulti=[&](GpuJob *job) -> unsigned {
        if(__atomic_load_n(&job->marking,__ATOMIC_ACQUIRE) || (job->cold && !job->skipped))return NotYet;
        unsigned lane=(job->rank==GpuJob::Desktop)?unsigned(Desktop):1u;
        if(job->rank!=GpuJob::Desktop) {
            if(!job->owner) {
                lane=Low;
            } else {
                while(lane<lane_count_ && !(snap[lane].depth && snap[lane].owner==job->owner))++lane;
                if(lane>=lane_count_)lane=FreeLane;
            }
        }
        if(lane!=FreeLane && snap[lane].depth>=RingDepth)return NotYet;
        const GpuTimeline &queue=*job->queue;
        const uint64_t prev=job->value-1u;
        if(queue.promisedAny()!=prev)return NotYet;
        const auto met=[&](const GpuMoment &moment) {
            return !moment.timeline || moment.timeline->reached()>=moment.value ||
                (lane!=FreeLane && moment.timeline->promised[lane]>=moment.value);
        };
        if(!met({job->queue,prev}))return NotYet;
        for(unsigned i=0;i<job->waitCount();++i)if(!met(job->wait()[i]))return NotYet;
        return lane;
    };
    const auto snapRestLeadCapped=[&](const GpuJob *job,uint8_t lane) -> bool {
        if(!job->owner || job->owner->render_server || !snap[lane].depth)return false;
        const uint64_t ahead=a830NsToAbs(FairAheadNs);
        const uint64_t mine=snapEffectiveUsed(job->owner);
        for(unsigned k=0;k<snap[lane].rest_count;++k) {
            const auto &e=snap[lane].rest_owners[k];
            if(e.owner==job->owner)continue;
            if(mine>e.used && (mine-e.used)>=ahead)return true;
        }
        if(snap[lane].rest_overflow) {
            GpuHeld held(completion_);
            for(const GpuJob *r=lanes_[lane].running.first;r;r=r->next) {
                if(!r->owner || r->owner==job->owner || r->owner->render_server || r->skipped)continue;
                uint64_t theirs=__atomic_load_n(&r->owner->used,__ATOMIC_RELAXED);
                if(r==lanes_[lane].running.first && lanes_[lane].job_since && now>lanes_[lane].job_since)
                    theirs+=(now-lanes_[lane].job_since);
                if(mine>theirs && (mine-theirs)>=ahead)return true;
            }
        }
        for(GpuJob *p=pending_.first;p;p=p->next) {
            if(!p->owner || p->owner==job->owner || p->owner->render_server || p->rank!=GpuJob::Rest)continue;
            if(!depsReady(p,lane))continue;
            const uint64_t theirs=snapEffectiveUsed(p->owner);
            if(mine>theirs && (mine-theirs)>=ahead)return true;
        }
        return false;
    };

    IOReturn status=kIOReturnSuccess;
    snapAdvanceFairLeast();

    if(multiAppLanes()) {
        /* N-ring fair-share placement (erhai a0d964f3, ready for 4-ring A735 once live-verified):
         * Desktop (lane 0) first, then programs waiting for a FreeLane ordered by lowest virtual GPU
         * time, then additional work for already-assigned rings (up to RingDepth). Stopping when all
         * app rings are busy and a program waits for a FreeLane ensures busy rings drain and yield. */
        for(;;) {
            GpuJob **best=nullptr;
            unsigned on=NotYet;
            const auto sooner=[&](const GpuJob *job,unsigned lane) {
                if(!best)return true;
                const GpuJob *const than=*best;
                const auto kind=[](unsigned to) {return to==FreeLane?1u:to==Desktop?0u:2u;};
                if(kind(lane)!=kind(on))return kind(lane)<kind(on);
                if(lane==FreeLane && job->owner!=than->owner) {
                    const uint64_t ju=snapEffectiveUsed(job->owner),tu=snapEffectiveUsed(than->owner);
                    if(ju!=tu)return ju<tu;
                    const uint64_t js=ownerServed(job->owner),ts=ownerServed(than->owner);
                    if(js!=ts)return js<ts;
                }
                return job->queue->served<than->queue->served;
            };
            for(GpuJob **at=&pending_.first;*at;at=&(*at)->next) {
                if(const unsigned lane=snapLaneForMulti(*at);lane!=NotYet && sooner(*at,lane)) {best=at;on=lane;}
            }
            if(!best)break;
            GpuJob *const job=*best,*const next=job->next;
            if(on==FreeLane) {
                if((on=pickFreeAppLane())==NotYet)break;
                if(preempt_.enter_lane && job->owner)
                    preempt_.enter_lane(preempt_.context,on,ownerUsed(job->owner));
            }
            if((status=emit(job,uint8_t(on))))break;
            refreshLane(on);
            *best=next;
            if(!next)pending_.last=best;
            *placed=true;
        }
    } else {
        /* 1-ring / 2-ring A735 default placement:
         * Desktop -> Before -> Rest (fair-share virtual GPU time with 4 ms lead cap, idle catch-up,
         * and per-owner / per-queue round-robin tie-breaking). */
        for(bool again=true;again;) {
            again=false;                               /* a job placed can be what an earlier one waits for */
            const bool ws_busy=desktopBusy();
            for(int want=int(GpuJob::Desktop);want>=int(GpuJob::Rest);--want) {
                if(want==int(GpuJob::Rest)) {
                    for(;;) {
                        GpuJob **best=nullptr;
                        for(GpuJob **at=&pending_.first;*at;at=&(*at)->next) {
                            GpuJob *job=*at;
                            if(int(job->rank)!=want)continue;
                            const uint8_t lane=laneFor2Ring(job);
                            if(!runnable(job,lane,now))continue;
                            if(!ws_busy && snapRestLeadCapped(job,lane))continue;
                            if(!best) {best=at;continue;}
                            const GpuJob *const than=*best;
                            if(job->owner!=than->owner) {
                                const uint64_t ju=snapEffectiveUsed(job->owner),tu=snapEffectiveUsed(than->owner);
                                if(ju!=tu) {if(ju<tu)best=at;continue;}
                                const uint64_t js=ownerServed(job->owner),ts=ownerServed(than->owner);
                                if(js!=ts) {if(js<ts)best=at;continue;}
                            }
                            if(job->queue->served<than->queue->served)best=at;
                        }
                        if(!best)break;
                        GpuJob *const job=*best,*const next=job->next;
                        const uint8_t emit_lane=laneFor2Ring(job);
                        if((status=emit(job,emit_lane))) {again=false;break;}
                        refreshLane(emit_lane);
                        *best=next;
                        if(!next)pending_.last=best;
                        again=*placed=true;
                        if(ws_busy)break;              /* while Desktop is queued/on-ring, at most 1 Rest in flight */
                    }
                    if(status)break;
                    continue;
                }
                for(GpuJob **at=&pending_.first;*at;) {
                    GpuJob *job=*at;
                    if(int(job->rank)!=want) {at=&job->next;continue;}
                    const uint8_t lane=laneFor2Ring(job);
                    if(!runnable(job,lane,now)) {at=&job->next;continue;}
                    GpuJob *const next=job->next;
                    if((status=emit(job,lane))) {again=false;break;}
                    refreshLane(lane);
                    *at=next;
                    if(!next)pending_.last=at;
                    again=*placed=true;
                }
                if(status)break;
            }
        }
    }

    complete();                                        /* a short one may have passed before it was on running_ */
    const bool ring_full=(status==kIOReturnBusy || status==kIOReturnNoResources);
    if((!status || ring_full) && dual()) {
        const IOReturn pst=callPreemptTurn();
        if(pst)status=pst;
    }
    return (status==kIOReturnBusy || status==kIOReturnNoResources)?kIOReturnSuccess:status;   /* a full ring: its next completion places more */
}

bool GpuScheduler::preemptComplete()
{
    if(!dual())return false;
    if(preempt_.complete_lanes)return preempt_.complete_lanes(preempt_.context,busyMask());
    if(preempt_.complete)return preempt_.complete(preempt_.context,laneBusy(High),laneBusy(Low));
    return false;
}

bool GpuScheduler::tick()
{
    if(halted_)return true;
    complete();
    unsigned active=(lane_count_>1u && preempt_.current_lane)?preempt_.current_lane(preempt_.context):0u;
    if(active>=lane_count_)active=0u;
    const uint64_t now=a830Now();
    bool alone=true;
    bool any_probe=false;
    bool probe_overdue=false;
    {
        GpuHeld held(completion_);
        for(unsigned l=0;l<lane_count_;++l) {
            RingLane &lane=lanes_[l];
            const GpuJob *const job=lane.running.first;
            const uint32_t pseq=__atomic_load_n(&lane.probe_seq,__ATOMIC_ACQUIRE);
            if(pseq) {
                any_probe=true;
                if(lane.probe_at && now>lane.probe_at && a830AbsToNs(now-lane.probe_at)>ProbeTimeoutNs)
                    probe_overdue=true;
            }
            alone&=(l==active)
                ?(job && job->seq==lane.ticked)
                :(!job && !pseq);
            lane.ticked=job?job->seq:0u;
        }
        if(alone && lanes_[active].running.first->skipped)halted_=true;
    }
    if(halted_)return false;
    if(any_probe) {
        /* A liveness probe is already in flight on another lane: do not spam another CP_NOP.
         * Drive preempt turn so timeouts/nudges advance, and fail if the probe exceeded ProbeTimeoutNs (5 s). */
        if(callPreemptTurn()!=kIOReturnSuccess)return false;
        return !probe_overdue;
    }
    if(!alone)return true;
    if(!dual())return true;
    const unsigned probe_lane=(active==Desktop)?1u:unsigned(Desktop);
    NativeAdrenoRing *const probe_ring=lanes_[probe_lane].ring;
    if(!probe_ring)return true;
    uint32_t nop[2]={},seq=0;
    AdrenoPM4Type7(GPU_PM4_CP_NOP,1,nop);
    uint32_t next=__atomic_load_n(&next_seq_,__ATOMIC_RELAXED)+1u;
    if(!next)next=1u;
    const IOReturn st=probe_ring->submitFramed(nop,2,next,&seq);
    if(st)return false;
    __atomic_store_n(&next_seq_,seq,__ATOMIC_RELEASE);
    {
        GpuHeld held(completion_);
        lanes_[probe_lane].probe_at=now;
        __atomic_store_n(&lanes_[probe_lane].probe_seq,seq,__ATOMIC_RELEASE);
    }
    complete();
    return callPreemptTurn()==kIOReturnSuccess;
}

/* Under completion_. */
void GpuScheduler::finish(GpuJob *job,uint64_t busy_since,unsigned lane)
{
    GpuTimeline &queue=*job->queue;
    if(job->skipped && queue.faults.slots)queue.faults.slots->store(queue.faults.slot,job->value);
    const uint64_t now=a830Now();
    RingLane &l=lanes_[lane];
    const uint64_t dt=(l.job_since && now>l.job_since)?(now-l.job_since):0ull;
    l.job_since=now;
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
    if(!job->skipped && MUYU_GPU_TRACE_ON()) {
        uint64_t start=0,end=0;
        const uint32_t stamped=l.ring?l.ring->timeline(job->seq,&start,&end):0u;
        if((stamped&0x1fu)==0x1fu && start!=0 && end>=start) {
            MUYU_GPU_TRACE(kErhaiTraceGpuHwSpan,job->seq,erhaiXoTicksToUsSat(end-start),
                           uint32_t(lane)|(stamped<<8));
        } else if(dt) {
            const uint64_t us=a830AbsToNs(dt)/1000ull;
            MUYU_GPU_TRACE(kErhaiTraceGpuHwSpan,job->seq,us>UINT32_MAX?UINT32_MAX:uint32_t(us),
                           uint32_t(lane)|(stamped<<8));
        }
    }
#endif
    if(!l.running.first)__atomic_store_n(&l.owner,static_cast<const GpuConnection *>(nullptr),__ATOMIC_RELEASE);
    if(job->owner) {
        if(!job->skipped && !job->owner->render_server) {
            uint64_t cur=__atomic_load_n(&job->owner->used,__ATOMIC_RELAXED);
            if(preempt_.lane_used) {
                const uint64_t lu=preempt_.lane_used(preempt_.context,lane);
                if(lu>cur)cur=lu;
            } else {
                cur+=dt;
            }
            __atomic_store_n(&job->owner->used,cur,__ATOMIC_RELAXED);
            /* If this program ran completely alone (nothing pending and no other non-Desktop owner
             * on any lane), advance fair_least_ so an idle client arriving later catches up to
             * fair_least_ - FairAheadNs rather than hoarding unbounded idle credit. */
            if(!pending()) {
                bool other_active=false;
                for(unsigned k=0;k<lane_count_;++k) {
                    for(const GpuJob *r=lanes_[k].running.first;r;r=r->next) {
                        if(r->owner && r->owner!=job->owner && !r->owner->render_server) {
                            other_active=true;break;
                        }
                    }
                    if(other_active)break;
                }
                if(!other_active) {
                    uint64_t prev=__atomic_load_n(&fair_least_,__ATOMIC_RELAXED);
                    while(cur>prev && !__atomic_compare_exchange_n(&fair_least_,&prev,cur,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {}
                }
            }
        }
        if(job->lane<MaxLanes)__atomic_fetch_sub(&job->owner->on_lane[job->lane],1u,__ATOMIC_RELEASE);
        if(!job->owner->render_server)__atomic_fetch_sub(&job->owner->scheduled,1u,__ATOMIC_ACQ_REL);
    }
    if(job->rank==GpuJob::Desktop) {
        __atomic_store_n(&desktop_at_,now,__ATOMIC_RELAXED);
        __atomic_fetch_sub(&desktop_,1u,__ATOMIC_RELEASE);
    }
    queue.run={job->seq,busy_since,now};
    queue.advance(job->value);
    for(unsigned i=0;i<job->signals;++i)job->signal()[i].timeline->advance(job->signal()[i].value);
    __atomic_fetch_sub(&queue.on_ring,1,__ATOMIC_RELAXED);
    if(job->rank==GpuJob::Rest)__atomic_fetch_sub(&rest_on_ring_,1u,__ATOMIC_RELEASE);
    __atomic_fetch_sub(&l.jobs,1u,__ATOMIC_RELEASE);
    __atomic_fetch_add(&retired_count_,1ull,__ATOMIC_RELEASE);
    done_.add(job);
}

bool GpuScheduler::complete()
{
    GpuHeld held(completion_);
    bool any=false;
    for(unsigned l=0;l<lane_count_;++l) {
        RingLane &lane=lanes_[l];
        if(!lane.ring)continue;
        const volatile uint32_t *memptrs=lane.ring->memptrs();
        if(!memptrs)continue;
#if defined(__aarch64__)
        __asm__ volatile("dsb ld" ::: "memory");
#endif
        const uint32_t fence=__atomic_load_n(const_cast<const uint32_t *>(&memptrs[GPU_MEMPTRS_FENCE_OFF/4]),__ATOMIC_ACQUIRE);
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
        if(fence!=lane.seen)MUYU_GPU_TRACE(kErhaiTraceGpuRetire,fence,lane.seen,l);
#endif
        lane.seen=fence;
        if(int32_t(fence-__atomic_load_n(&seen_,__ATOMIC_RELAXED))>0)
            __atomic_store_n(&seen_,fence,__ATOMIC_RELEASE);
        if(const uint32_t pseq=__atomic_load_n(&lane.probe_seq,__ATOMIC_ACQUIRE);pseq && passed(fence,pseq)) {
            lane.probe_at=0;
            __atomic_store_n(&lane.probe_seq,0u,__ATOMIC_RELEASE);
            any=true;
        }
        for(;lane.running.first && passed(fence,lane.running.first->seq);any=true)
            finish(lane.running.pop(),lane.busy_since,l);
    }
    return any;
}

bool GpuScheduler::ran(const GpuMoment &moment,GpuRun *run)
{
    GpuHeld held(completion_);
    if(moment.timeline->value!=moment.value)return false;
    *run=moment.timeline->run;
    return true;
}

GpuJob *GpuScheduler::takeDone()
{
    GpuHeld held(completion_);
    return done_.take();
}

GpuJob *GpuScheduler::rewind(bool blame,Replay &replay)
{
    complete();
    unsigned active=(lane_count_>1u && preempt_.current_lane)?preempt_.current_lane(preempt_.context):0u;
    if(active>=lane_count_)active=0u;
    GpuJob *skipped=nullptr,*rest=nullptr;
    GpuJobList others;
    {
        GpuHeld held(completion_);
        for(unsigned l=0;l<MaxLanes;++l) {
            lanes_[l].ticked=0;
            lanes_[l].probe_at=0;
            __atomic_store_n(&lanes_[l].probe_seq,0u,__ATOMIC_RELEASE);
        }
        rest=lanes_[active].running.take();
        uint64_t blamed_since=lanes_[active].busy_since;
        for(unsigned l=0;l<lane_count_;++l) {
            if(l==active)continue;
            GpuJob *taken=lanes_[l].running.take();
            if(!taken)continue;
            if(!rest) {
                rest=taken;
                blamed_since=lanes_[l].busy_since;
            } else {
                GpuJobList tmp;
                tmp.first=taken;
                GpuJob *tail=taken;
                while(tail->next)tail=tail->next;
                tmp.last=&tail->next;
                others.add(tmp);
            }
        }
        if(rest && (blame || rest->stood)) {
            skipped=rest;rest=rest->next;
            skipped->skipped=true;
            finish(skipped,blamed_since,skipped->lane);
        } else if(rest) {
            rest->stood=true;
        }
        for(unsigned l=0;l<MaxLanes;++l) {
            __atomic_store_n(&lanes_[l].jobs,0u,__ATOMIC_RELEASE);
            __atomic_store_n(&lanes_[l].owner,static_cast<const GpuConnection *>(nullptr),__ATOMIC_RELEASE);
            lanes_[l].job_since=0;
        }
        __atomic_store_n(&rest_on_ring_,0u,__ATOMIC_RELEASE);
    }
    /* Append other lanes' unfinished jobs behind active lane's remaining jobs for replay. */
    if(others.first) {
        if(!rest)rest=others.first;
        else {
            GpuJob *tail=rest;
            while(tail->next)tail=tail->next;
            tail->next=others.first;
        }
    }
    replay={};
    if(skipped) {
        skipped->queue->forget();
        __atomic_store_n(&skipped->queue->on_ring,0,__ATOMIC_RELAXED);
        for(unsigned i=0;i<skipped->signals;++i)skipped->signal()[i].timeline->forget();
    }
    GpuJob **last=&rest;
    for(GpuJob *job=rest;job;job=job->next) {
        if(job->owner && job->lane<MaxLanes)
            __atomic_fetch_sub(&job->owner->on_lane[job->lane],1u,__ATOMIC_RELEASE);
        if(!job->skipped) {
            if(!skipped || job->owner!=skipped->owner)++replay.others;
            else if(job->queue!=skipped->queue)++replay.siblings;
        }
        last=&job->next;
        job->queue->forget();
        __atomic_store_n(&job->queue->on_ring,0,__ATOMIC_RELAXED);
        for(unsigned i=0;i<job->signals;++i)job->signal()[i].timeline->forget();
    }
    if(rest) {
        *last=pending_.first;
        if(!pending_.first)pending_.last=last;
        pending_.first=rest;
    }
    return skipped;
}
