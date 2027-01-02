/* SPDX-License-Identifier: MIT */
#ifndef GPU_SCHEDULER_H
#define GPU_SCHEDULER_H
#include "GpuTimeline.h"
#include "NativeAdrenoRing.h"
struct GpuConnection;
struct GpuSurface;

/* A submission, from the call until its fence passed and its references went. */
struct GpuJob {
    enum Rank : uint8_t {Rest=0,Before=1,Desktop=2};
    GpuJob *next=nullptr;                              /* on the list it is on */
    GpuConnection *owner=nullptr;
    GpuJob *earlier=nullptr,*later=nullptr;            /* its connection's unfinished jobs */
    uint64_t serial=0;                                 /* its place among its connection's jobs */
    GpuTimeline *queue=nullptr;
    uint64_t value=0;                                  /* the queue's value once it is done */
    uint32_t context=0,seq=0;                          /* the GPU state it runs in; the ring's number for it */
    int pid=0;
    GpuTimeline *held_by=nullptr;                      /* not in the line yet: on this timeline's list */
    GpuJob *next_marked=nullptr;                       /* jobs whose surfaces one thread marks */
    bool marking=false;                                /* that is not done: not on the ring yet */
    uint32_t cold=0;                                   /* of its surfaces, those whose pages are not the GPU's yet; under the scheduler's lock */
    bool skipped=false;                                /* it runs nothing and still signals */
    bool stood=false;                                  /* the GPU was in it when a recovery that blamed nobody began */
    Rank rank=Rest;                                    /* Desktop (render_server), Before (hurried prerequisite), or Rest */
    uint8_t lane=0;                                    /* ring lane (0=High, 1=Low) it was emitted onto */
    uint16_t ibs=0,surfaces=0,writes=0,signals=0;      /* writes: how many of its surfaces, the first ones, it writes */
    uint16_t waits=0;                                  /* one per surface, for the write it follows, and the caller's */

    /* Each surface remembers only its latest writer. Even a skipped writer must retire after its predecessor. */
    unsigned waitCount() const {return skipped?writes:waits;}
    GpuMoment *wait() {return reinterpret_cast<GpuMoment *>(this+1);}
    GpuMoment *signal() {return wait()+waits;}
    GpuSurface **surface() {return reinterpret_cast<GpuSurface **>(signal()+signals);}
    GpuIb *ib() {return reinterpret_cast<GpuIb *>(surface()+surfaces);}
    static size_t bytes(size_t ibs,size_t surfaces,size_t waits,size_t signals)
    {return sizeof(GpuJob)+(waits+signals)*sizeof(GpuMoment)+surfaces*sizeof(GpuSurface *)+ibs*sizeof(GpuIb);}
};
inline void GpuJobList::add(GpuJob *job) {job->next=nullptr;*last=job;last=&job->next;}
inline GpuJob *GpuJobList::pop() {GpuJob *job=first;if(job && !(first=job->next))last=&first;return job;}

/* Optional dual/multi-ring hardware preemption callbacks supplied by the board bridge when preempt=1. */
struct GpuPreemptOps {
    void *context=nullptr;
    IOReturn (*turn)(void *context,bool high_busy,bool low_busy)=nullptr;
    bool (*complete)(void *context,bool high_busy,bool low_busy)=nullptr;
    unsigned (*current_lane)(void *context)=nullptr;
    /* Optional N-ring (count >= 3) hooks; leave nullptr for A735 2-ring default mode. */
    IOReturn (*turn_lanes)(void *context,uint32_t busy_mask)=nullptr;
    bool (*complete_lanes)(void *context,uint32_t busy_mask)=nullptr;
    void (*enter_lane)(void *context,unsigned lane,uint64_t used)=nullptr;
    uint64_t (*lane_used)(void *context,unsigned lane)=nullptr;
    /* Optional lock-free predicate: true when an idle Ring 1 -> Ring 0 auto-return (PR #44 IFPC OOB)
     * or an in-flight idle return switch needs drive()/pollPreempt() even with busyMask() == 0. */
    bool (*idle_return_needed)(void *context)=nullptr;
};

/* Which job of the line goes on which ring next, and what is done. Each ring runs jobs one after another with the caches flushed
 * between them, so a job whose turn waits for work already on the SAME ring may follow it there; cross-lane dependencies wait
 * for completion (or get promoted to High via hurry() in 2-ring mode).
 *
 * Virtual-time fair-share across competing client programs (4 ms lead cap, idle catch-up, queue round-robin) prevents heavy
 * background workloads from starving interactive apps, and the single-lane-per-owner invariant guarantees a program's own jobs
 * never interrupt each other (keeping Turnip's single per-device visibility stream intact).
 * Supports 1..MaxLanes (4) rings cleanly while keeping A735 hardware default at 2 rings (High=0, Low=1). */
class GpuScheduler final {
public:
    enum : size_t {MaxIbs=(GpuMaxInput-sizeof(GpuSubmit))/sizeof(GpuIb)};
    /* A queue's next job waits in software while RingDepth of its jobs are on the ring: one runs, one is ready behind it, and a process that
     * submits many stands in front of everyone else's work with no more than that. In dual-ring mode when Desktop is completely idle
     * (!desktopActive(now)), Rest queues pipeline up to RestIdleDepth (3) jobs on Ring 1 to eliminate front-end stalls on short draw/compute bursts. */
    enum : unsigned {RingDepth=2,RestIdleDepth=3,Lanes=2,MaxLanes=GpuTimeline::MaxLanes};
    enum Lane : uint8_t {High=0,Desktop=0,Low=1};
    /* Tight 5 ms post-composite window after a Desktop job finishes:
     *   - While Desktop is queued or in flight (desktop_ > 0): Rest is strictly gated to depth 1.
     *   - When desktop_ == 0 within DesktopNs (5 ms): Rest pipelines to depth 2 (RingDepth).
     *   - When desktop_ == 0 past DesktopNs (!desktopActive): Rest pipelines to depth 3 (RestIdleDepth) in 2-ring mode. */
    static constexpr uint64_t DesktopNs=UINT64_C(5000000);
    /* Fair-share virtual GPU time parameters (erhai a0d964f3): 4 ms lead cap + idle catch-up bound, 1 ms switch cost. */
    static constexpr uint64_t FairAheadNs=UINT64_C(4000000);
    static constexpr uint64_t FairInterruptNs=UINT64_C(1000000);
    /* 1-second empty-job liveness probe timeout: only genuinely non-yielding jobs > 5 s are declared hung.
     * Note on MuyuGpuTurnipRings alignment: tick() submits a CP_NOP probe on the opposite lane at t0
     * (probe_at = t0), while MuyuGpuTurnipRings::turn() waits PatienceNs (100 ms) before triggering a
     * contested High->Low preemption switch (and NativeAdrenoPreempt::timedOut() uses SwitchTimeoutUs,
     * 5 s default or tunable via muyu-gpu-turnip-switch-ms). If a hung shaded job on High triggers
     * probe_overdue at t0 + ProbeTimeoutNs slightly before the hardware switch timeout completes,
     * the first recovery runs with blame=false (marking job->stood=true) and a second hang blames
     * and skips the job cleanly. */
    static constexpr uint64_t ProbeTimeoutNs=UINT64_C(5000000000);

    /* The caller's lock serializes everything but complete() and takeDone().
     * Single-ring mode (low == nullptr) and 2-ring mode (high + low) stay 100% backward compatible. */
    bool init(NativeAdrenoRing *high,NativeAdrenoRing *low=nullptr,const GpuPreemptOps *preempt=nullptr);
    /* Generalized N-ring init (1 <= count <= MaxLanes; lane 0 = Desktop/High, lanes 1..count-1 = App/Rest). */
    bool init(NativeAdrenoRing *const *rings,unsigned count,const GpuPreemptOps *preempt=nullptr);
    void add(GpuJob *job);
    /* Transitively promotes pending Rest jobs waited on by Desktop/Before jobs (2-ring mode) so WindowServer never waits behind Rest. */
    void hurry(GpuJob *job);
    bool pending() const {return __atomic_load_n(&pending_.first,__ATOMIC_RELAXED)!=nullptr;}
    bool dual() const {return lane_count_>=2u;}
    unsigned laneCount() const {return lane_count_;}
    bool multiAppLanes() const {return lane_count_>=3u;}
    bool laneRunning(unsigned lane) const {return lane<lane_count_ && __atomic_load_n(&lanes_[lane].running.first,__ATOMIC_RELAXED)!=nullptr;}
    bool laneBusy(unsigned lane) const
    {
        return lane<lane_count_ && (laneRunning(lane) || __atomic_load_n(&lanes_[lane].probe_seq,__ATOMIC_ACQUIRE)!=0u);
    }
    uint32_t busyMask() const
    {
        uint32_t mask=0;
        for(unsigned l=0;l<lane_count_;++l)if(laneBusy(l))mask|=1u<<l;
        return mask;
    }
    bool needsTurn() const
    {
        return dual() && (preempt_.turn || preempt_.turn_lanes) &&
               (busyMask()!=0u || (preempt_.idle_return_needed && preempt_.idle_return_needed(preempt_.context)));
    }
    uint32_t desktopCount() const {return __atomic_load_n(&desktop_,__ATOMIC_ACQUIRE);}
    uint64_t fairLeast() const {return __atomic_load_n(&fair_least_,__ATOMIC_ACQUIRE);}
    /* Puts every job that can run on the ring(s); placed: whether there was one. The GPU is held awake. */
    IOReturn place(bool *placed);
    /* Called from deferred CP_SW completion handler under the device lock with the GPU awake. */
    bool preemptComplete();
    void halt(bool halted) {halted_=halted;}
    /* About once a second, the GPU held awake. A job that has had it to itself since the last tick is probed with a CP_NOP
     * on another lane (in multi-ring mode); if a probe stays unretired > 5 s or the lone job is skipped (closed client),
     * returns false to trigger hang recovery. */
    bool tick();
    /* Any context, the fence interrupt's included: publishes what the ring(s) finished; whether that was anything. */
    bool complete();
    bool running() const
    {
        for(unsigned l=0;l<lane_count_;++l)if(laneRunning(l))return true;
        return false;
    }
    uint32_t runningDepth() const
    {
        uint32_t total=0u;
        for(unsigned l=0u;l<lane_count_;++l)total+=lanes_[l].depth();
        return total;
    }
    uint32_t seenFence() const {return __atomic_load_n(&seen_,__ATOMIC_ACQUIRE);}
    uint64_t retiredCount() const {return __atomic_load_n(&retired_count_,__ATOMIC_ACQUIRE);}
    uint32_t lastSubmitted() const {return __atomic_load_n(&next_seq_,__ATOMIC_ACQUIRE);}
    GpuJob *takeDone();
    /* False when the timeline has moved on since. */
    bool ran(const GpuMoment &,GpuRun *);
    /* The GPU stopped for a recovery. The job it stood in is skipped when the hang can be a job's fault (or it stood there twice); the rest
     * go back to the front of the line. Other queues of the same connection can run again unless the connection is closed or revoked. */
    struct Replay {uint32_t others=0,siblings=0;};
    GpuJob *rewind(bool blame,Replay &replay);
    template<class F> void eachPending(F f) {for(GpuJob *job=pending_.first;job;job=job->next)f(job);}
    GpuSpin &completion() {return completion_;}

private:
    enum : unsigned {NotYet=~0u,FreeLane=MaxLanes};
    struct RingLane {
        NativeAdrenoRing *ring=nullptr;
        GpuJobList running;                            /* under completion_; in ring order */
        const GpuConnection *owner=nullptr;            /* owner of last job on this lane, under completion_ */
        uint64_t busy_since=0;                         /* under completion_; when lane became non-empty */
        uint64_t job_since=0;                          /* under completion_; when current head job started */
        uint32_t seen=0;
        uint32_t ticked=0;                             /* head seq observed on previous tick(), under completion_ */
        uint32_t jobs=0;                               /* count of jobs in running, under completion_ */
        uint32_t probe_seq=0;                          /* pending tick() CP_NOP liveness probe fence, 0 when none */
        uint64_t probe_at=0;                           /* mach_absolute_time when probe_seq was submitted */
        unsigned depth() const {return __atomic_load_n(&jobs,__ATOMIC_ACQUIRE);}
        const GpuConnection *currentOwner() const {return __atomic_load_n(&owner,__ATOMIC_ACQUIRE);}
    };
    RingLane lanes_[MaxLanes]{};
    GpuPreemptOps preempt_{};
    unsigned lane_count_=1u;
    GpuSpin completion_;
    GpuJobList pending_;                               /* the line */
    GpuJobList done_;                                  /* under completion_ */
    bool halted_=false;
    uint32_t seen_=0;                                  /* latest fence across lanes, for watchdog & trace */
    uint64_t retired_count_=0;                         /* monotonic count of finished jobs across all lanes */
    uint32_t next_seq_=0;                              /* monotonic fence counter shared across lanes */
    uint32_t rest_on_ring_=0;                          /* in-flight Rest jobs across lanes */
    uint32_t desktop_=0;                               /* Desktop jobs in pending_ + on ring(s) */
    uint64_t desktop_at_=0;                            /* mach_absolute_time when the last Desktop job finished */
    uint64_t fair_least_=0;                            /* monotonic virtual GPU time floor (mach_absolute_time ticks) */
    uint64_t placed_=0;                                /* monotonic placement counter for queue/owner tie-breaking */
    /* Room for MaxIbs IBs (4 dwords each) plus 7-dword between-IB yield markers on Low ring. */
    uint32_t words_[MaxIbs*11]{};
    uint8_t laneFor2Ring(const GpuJob *job) const {return (lane_count_>=2u && job->rank==GpuJob::Rest)?uint8_t(Low):uint8_t(High);}
    unsigned laneForMulti(GpuJob *job) const;
    unsigned pickFreeAppLane() const;
    bool desktopBusy() const;
    bool desktopActive(uint64_t now) const;
    unsigned restDepth(uint64_t now) const;
    bool dependsOn(const GpuJob *later,const GpuJob *earlier) const;
    bool ownerOnOtherLane(const GpuConnection *owner,unsigned target_lane) const;
    bool depsReady(GpuJob *job,uint8_t lane) const;
    bool runnable(GpuJob *job,uint8_t lane,uint64_t now) const;
    uint64_t effectiveUsed(const GpuConnection *owner,uint64_t now) const;
    void advanceFairLeast(uint64_t now);
    bool restLeadCapped(const GpuJob *job,uint8_t lane,uint64_t now) const;
    IOReturn callPreemptTurn();
    IOReturn emit(GpuJob *job,uint8_t lane);
    void finish(GpuJob *job,uint64_t busy_since,unsigned lane);
};
#endif
