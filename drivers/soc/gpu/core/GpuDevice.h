/* SPDX-License-Identifier: MIT */
#ifndef GPU_DEVICE_H
#define GPU_DEVICE_H
#include "GpuMemory.h"
#include "GpuScheduler.h"
#include "GpuSpace.h"
class IOMemoryMap;

/* What the core asks of the rest of the kernel. */
struct GpuServices {
    void *context;
    /* Held while jobs go on the ring; acquire wakes the GPU and fails while it is lost or the system sleeps. */
    IOReturn (*acquire)(void *);
    void (*release)(void *);
    bool (*awake)(void *);                             /* acquire would not have to wait */
    void (*placed)(void *);                            /* the GPU got jobs: the governor's sign of work */
    bool (*polled)(void *);                            /* no fence interrupt comes */
    void (*ring_failed)(void *);                       /* the ring takes nothing until a recovery */
    void (*log)(const char *line);
    /* An IOSurface the task may look up (retained), with its memory. */
    bool (*surface)(void *task,uint32_t id,void **surface,IOMemoryDescriptor **memory,uint64_t *offset,uint64_t *bytes);
    /* For a surface the GPU may write: null when there is no memory. Once it was marked as written, the next CPU lock of the surface takes
     * the mark off and calls waitSurface(watch). These three take the surface's lock: never under the device's. */
    void *(*surface_watch)(void *surface);
    void (*surface_written)(void *watch);
    void (*surface_done)(void *surface,void *watch);   /* watch: or null */
    /* A descriptor's memory in a task: write-back, or write-combined; null when refused. address receives where. */
    IOMemoryMap *(*map)(IOMemoryDescriptor *,void *task,bool cached,uint64_t *address);
    void (*unmap)(IOMemoryMap *);
    void (*page_done)(void *page_owner);               /* nothing writes a connection's shared page any more */
};
struct GpuDeviceConfig {
    NativeAdrenoRing *ring;
    GpuSpace *space;
    GpuServices services;
    GpuInfo info;                                      /* page is the connection's */
    unsigned output_bits;
    uint64_t render_reserve;                           /* what of the budget only the render server may take */
    bool surface_coherent=false;                       /* muyu-gpu-surface-coherent=1 && coherenceProbe() passed */
    NativeAdrenoRing *low_ring=nullptr;                /* secondary Low ring when muyu-gpu-turnip-preempt=1 */
    GpuPreemptOps preempt{};                           /* dual/multi-ring preemption policy callbacks */
    NativeAdrenoRing *const *extra_rings=nullptr;      /* optional N-ring array (rings[0..ring_count-1]) ready for 4 rings */
    unsigned ring_count=0;                             /* 0 -> use ring (+ low_ring when non-null; A735 default 2) */
};

struct GpuBuffer {
    GpuConnection *owner=nullptr;
    GpuMemory memory;
    GpuRange range;
    GpuAccess access{};
    IOMemoryMap *cpu=nullptr;
    bool made=false;                                   /* the driver's pages, not a task's */
    GpuPurge wanted=GpuPurge::Keep,applied=GpuPurge::Keep;
    bool closed=false,queued=false;                    /* queued: on its connection's idle list */
    uint64_t after=0;                                  /* idle once the jobs up to this one are done */
    GpuBuffer *next=nullptr;
};
/* Cold, Asked (soon wired, by GpuDevice::work), Wired, Leaving (the sweeper unwires them). */
enum class GpuSurfacePages : uint8_t {Cold,Asked,Wired,Leaving};
struct GpuSurface {
    void *surface=nullptr;
    GpuMemory memory;
    GpuRange range;
    void *watch=nullptr;
    uint32_t surface_id=0;                             /* IOSurfaceID from importSurface() */
    uint32_t handles=0,jobs=0;                         /* unfinished jobs that name it, and one while its pages are Asked or Leaving */
    GpuSurfacePages pages=GpuSurfacePages::Cold;
    bool for_render_server=false;                      /* it asked for them, too */
    bool want_pin=false;                               /* asked again while Leaving; re-ask as soon as unpin() finishes */
    bool pinned_once=false;                            /* true once this tracked GpuSurface has been pinned */
    bool owner_uncached=false;                         /* pmap marks every page WC/NC: never map WB-IS */
    bool cached=false;                                 /* mapped WB-IS in the GPU SMMU */
    uint32_t idle_since=0;                             /* the tick its last job ended in */
    uint64_t last_use_seq=0;                           /* monotonic LRU tie-breaker within a tick */
    uint64_t asked=0;                                  /* when its pages were asked for */
    GpuSurface *next_asked=nullptr;
    GpuMoment written;                                 /* the newest write in the line, by any process */
    GpuSurface *next=nullptr;
    GpuSurface *hash_surface_next=nullptr;             /* intrusive chain in GpuDevice::surface_buckets_ */
    GpuSurface *hash_watch_next=nullptr;               /* intrusive chain in GpuDevice::watch_buckets_ */
};
struct GpuHandleEntry {
    enum Kind : uint8_t {None,Buffer,Surface,Queue,Event} kind=None;
    uint32_t generation=0;
    union {GpuBuffer *buffer;GpuSurface *surface;GpuTimeline *timeline;};
    GpuView *view=nullptr;                             /* a Queue's or an Event's */
    GpuHandleEntry():buffer(nullptr) {}
};
/* One client. It outlives its close until its last job and its last page are done. */
struct GpuConnection {
    /* Unfinished ones: 64 queues of 64 command buffers, an MTLCommandQueue's default. */
    enum : uint32_t {MaxJobs=4096};
    /* A program that hangs the GPU so many times, each within HangMemory of the last, gets no more of it (what Metal calls
     * MTLCommandBufferErrorAccessRevoked): an endless shader stops everybody for the hang timeout. The render server always does,
     * or the screen is gone. */
    enum : uint32_t {MaxHangs=3};
    static constexpr uint64_t HangMemory=UINT64_C(60000000000);   /* ns */

    uint32_t id=0,references=1;
    int pid=0;
    char name[20]={};
    bool render_server=false,closed=false;
    GpuSlots slots;
    void *page_owner=nullptr;
    GpuHandleEntry *handles=nullptr;
    size_t capacity=0,free_from=0;                     /* no free entry below free_from */
    GpuJob *first=nullptr,*last=nullptr;               /* unfinished, in the order of submission */
    uint64_t submitted=0;
    uint64_t used=0;                                   /* virtual GPU time (mach_absolute_time ticks) for fair-share */
    uint64_t served=0;                                 /* last placement sequence for fair tie-breaking */
    uint32_t scheduled=0;                              /* jobs currently in GpuScheduler (pending + on rings), atomic */
    uint32_t on_lane[GpuTimeline::MaxLanes]={};        /* jobs currently in flight on each ring lane, atomic */
    uint32_t unfinished=0,hangs=0;
    uint64_t hung_at=0;
    GpuBuffer *idle=nullptr,**idle_last=&idle;         /* closed, or to be made purgeable, once the GPU is done with them */
    uint64_t bytes=0;                                  /* of wired buffers */
    GpuConnection *next=nullptr;
    bool revoked() const {return hangs>=MaxHangs && !render_server;}
};

/* How long something took, for describe(). */
struct GpuTimes {
    static constexpr uint32_t Below[]={50,200,1000,5000,UINT32_MAX};   /* us */
    uint32_t counts[5]={};                             /* since the start */
    uint32_t longest=0;                                /* us, since the last describe() */
    /* True when it is the longest yet. */
    bool add(uint32_t us)
    {
        unsigned i=0;
        while(us>=Below[i] && i<4)++i;
        __atomic_fetch_add(&counts[i],1u,__ATOMIC_RELAXED);
        return us>__atomic_load_n(&longest,__ATOMIC_RELAXED);
    }
};

/* Lock-free atomic phase latency counters for surface pinning. */
struct GpuPinPhaseStats {
    uint64_t total_us=0;
    uint64_t count=0;
    uint64_t ms1_5=0;                                  /* 1000 <= us < 5000 */
    uint64_t ms5_plus=0;                               /* us >= 5000 */
    uint32_t max_us=0;
    void add(uint32_t us)
    {
        __atomic_fetch_add(&total_us,uint64_t(us),__ATOMIC_RELAXED);
        __atomic_fetch_add(&count,1ull,__ATOMIC_RELAXED);
        if(us>=5000u)__atomic_fetch_add(&ms5_plus,1ull,__ATOMIC_RELAXED);
        else if(us>=1000u)__atomic_fetch_add(&ms1_5,1ull,__ATOMIC_RELAXED);
        uint32_t prev=__atomic_load_n(&max_us,__ATOMIC_RELAXED);
        while(us>prev && !__atomic_compare_exchange_n(&max_us,&prev,us,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
};

struct GpuPinPhaseSnapshot {
    uint64_t total_us=0;
    uint64_t count=0;
    uint64_t ms1_5=0;
    uint64_t ms5_plus=0;
    uint32_t max_us=0;
};

/* Lock-free snapshot of surface pin observability counters (safe for sysctl & describe()). */
struct GpuPinStatsSnapshot {
    uint64_t new_surface_id=0;                         /* never-seen IOSurfaceID (in bounded 512-ID ring) first pinned */
    uint64_t repin_same_id=0;                          /* previously-seen IOSurfaceID evicted/destroyed and re-pinned */
    uint64_t repin_same_ptr=0;                         /* same tracked GpuSurface / IOSurface * unwired and re-pinned */
    uint64_t pin_failures=0;                           /* pin() calls that failed */
    GpuPinPhaseSnapshot lock_wait{};
    GpuPinPhaseSnapshot prepare{};
    GpuPinPhaseSnapshot segments{};
    GpuPinPhaseSnapshot map{};
    uint64_t pages_4k=0;
    uint64_t blocks_64k=0;
    uint64_t blocks_2m=0;
};

/* Bounded 512-entry FIFO hash set of recently-pinned IOSurfaceIDs.
 * Zero heap allocations, O(1) lookup/insert/evict via backward-shift deletion. Accessed under lock_. */
class GpuSeenSurfaceIds {
public:
    static constexpr uint32_t kRingSize=512u;
    static constexpr uint32_t kTableSize=1024u;        /* power of 2, load factor <= 0.5 */

    bool contains(uint32_t id) const
    {
        uint32_t idx=hash(id);
        while(uint16_t slot=slots_[idx]) {
            if(ring_[slot-1u].id==id)return true;
            idx=(idx+1u)&(kTableSize-1u);
        }
        return false;
    }

    /* Returns true if id was already in the bounded set; otherwise inserts id (evicting oldest if full). */
    bool see(uint32_t id)
    {
        if(contains(id))return true;
        const uint32_t pos=head_;
        if(ring_[pos].used)eraseSlot(ring_[pos].id,uint16_t(pos+1u));
        ring_[pos]={id,true};
        uint32_t idx=hash(id);
        while(slots_[idx])idx=(idx+1u)&(kTableSize-1u);
        slots_[idx]=uint16_t(pos+1u);
        head_=(head_+1u)&(kRingSize-1u);
        return false;
    }

private:
    struct Entry {uint32_t id=0;bool used=false;};
    Entry ring_[kRingSize]{};
    uint16_t slots_[kTableSize]{};                     /* 0 = empty, >0 = ring index + 1 */
    uint32_t head_=0;

    static constexpr uint32_t hash(uint32_t id)
    {
        return ((id*UINT32_C(2654435761))>>22)&(kTableSize-1u);
    }

    void eraseSlot(uint32_t id,uint16_t target)
    {
        uint32_t idx=hash(id);
        while(slots_[idx] && slots_[idx]!=target)idx=(idx+1u)&(kTableSize-1u);
        if(slots_[idx]!=target)return;
        for(uint32_t next=(idx+1u)&(kTableSize-1u);slots_[next];next=(next+1u)&(kTableSize-1u)) {
            const uint32_t nh=hash(ring_[slots_[next]-1u].id);
            if(((idx-nh)&(kTableSize-1u))<((next-nh)&(kTableSize-1u))) {
                slots_[idx]=slots_[next];
                idx=next;
            }
        }
        slots_[idx]=0u;
    }
};

class GpuDevice final {
public:
    IOReturn start(const GpuDeviceConfig &);

    /* page: GpuPageBytes of zeroed kernel memory, page_owner's until page_done. */
    GpuConnection *open(GpuPage *page,void *page_owner,int pid,const char *name,bool render_server);
    /* The client is gone: every wait ends and every handle goes. What it submitted finishes, except that jobs not on the ring yet run
     * nothing: what they still wait for may never come. */
    void close(GpuConnection *);
    /* After close, once no call uses the connection. */
    void forget(GpuConnection *);

    /* A program hears of what the render server's reserve, and as much again for the windows and the other programs, leave. */
    void info(const GpuConnection *c,GpuInfo *out) const
    {
        *out=config_.info;
        if(!c->render_server) {
            const uint64_t reserve=2*config_.render_reserve;
            out->budget_bytes=out->budget_bytes>reserve?out->budget_bytes-reserve:0;
        }
    }
    IOReturn createBo(GpuConnection *,void *task,const GpuBoCreate &,GpuBoCreated *);
    IOReturn setBoState(GpuConnection *,const GpuBoState &,uint32_t *before);
    IOReturn createQueue(GpuConnection *,GpuQueueCreated *);
    IOReturn createEvent(GpuConnection *,GpuTimeline *shared,uint64_t initial,GpuEventCreated *);
    GpuTimeline *copyEvent(GpuConnection *,uint64_t handle);                  /* retained; null unless it is an Event */
    IOReturn signal(GpuConnection *,const GpuPoint &);
    IOReturn submit(GpuConnection *,const void *input,size_t bytes,uint64_t *value);
    IOReturn wait(GpuConnection *,const void *input,size_t bytes);
    IOReturn closeHandle(GpuConnection *,uint64_t handle);

    /* For the other drivers: returns once the GPU's last write of the surface, of those submitted by now, is done. surface: or
     * its watch. run becomes that write's when it ended later than the run there. */
    IOReturn waitSurface(const void *surface,uint64_t deadline,GpuRun *run);

    /* The fence interrupt. */
    void completed() {if(started_)scheduler_.complete();}
    /* Soon after it, on a thread: references go, waiting jobs get their turn. */
    void retired();
    /* Deferred CP_SW preemption completion interrupt handler (called outside hardirq). */
    void preemptCompleted();
    /* Advances preemption slice expiration / A7XX idle-stuck nudges while rings have work. */
    void pollPreempt();
    /* About once a second: surfaces nothing used since the last tick give their pages back, and a lost interrupt is made good. */
    void tick();

    /* A recovery, in this order; the GPU stops between halt and rewind. */
    void halt(bool halted);                            /* false: retired() then puts the jobs back on the ring */
    uint32_t rewind(bool blame,GpuScheduler::Replay *replay);
    uint32_t rewind(bool blame,uint32_t *replayed)
    {
        GpuScheduler::Replay r{};
        const uint32_t n=rewind(blame,&r);
        if(replayed)*replayed=r.others+r.siblings;
        return n;
    }
    void lose();
    bool lost() const {return __atomic_load_n(&lost_,__ATOMIC_ACQUIRE);}
    bool running() const {return started_ && scheduler_.running();}
    uint32_t queueDepth() const {return started_?scheduler_.runningDepth():0u;}
    uint32_t seenFence() const {return started_?scheduler_.seenFence():0u;}
    uint64_t retiredCount() const {return started_?scheduler_.retiredCount():0ull;}
    uint32_t lastSubmitted() const {return started_?scheduler_.lastSubmitted():0u;}
    void faulted(uint64_t iova);
    /* The GPU's counter and mach_absolute_time at one instant; again after the GPU was off. */
    void setClock(uint64_t gpu,uint64_t cpu);

    size_t describe(char *out,size_t size);
    void pinStats(GpuPinStatsSnapshot *out) const;
    uint64_t wiredBytes() const {return __atomic_load_n(&wired_,__ATOMIC_RELAXED);}
    uint64_t budgetBytes() const {return config_.info.budget_bytes;}
    uint64_t renderReserve() const {return config_.render_reserve;}
    GpuSpace &space() {return *config_.space;}

private:
    enum : uint32_t {MaxHandles=65536,MaxIbDwords=0xfffff};   /* CP_INDIRECT_BUFFER's IB_SIZE, bits 0..19 (adreno_pm4.xml) */
    enum : unsigned {NumWorkers=4};                           /* concurrent surface pinning workers */
    enum : size_t {SurfaceBuckets=256};                       /* fixed power-of-2 hash table (trivially destructible) */
    static constexpr uint64_t RenderAddresses=UINT64_C(64)<<30;   /* of the space's 512 GiB, what only the render server may take */
    struct WorkerSlot {GpuDevice *device;unsigned index;};
    GpuDeviceConfig config_{};
    /* pages_ serializes what wires buffers and what gives pages back; lock_ everything else. pages_ comes first, then lock_, the scheduler's
     * and the space's. */
    GpuMutex pages_,lock_;
    GpuScheduler scheduler_;
    A830Call *sweeper_=nullptr,*workers_[NumWorkers]={};
    WorkerSlot worker_slots_[NumWorkers]={};
    uint32_t worker_busy_=0;
    GpuConnection *connections_=nullptr;
    GpuSurface *surfaces_=nullptr;
    GpuSurface *surface_buckets_[SurfaceBuckets]={};
    GpuSurface *watch_buckets_[SurfaceBuckets]={};
    GpuSurface *asked_=nullptr,**asked_last_=&asked_;  /* in the order they were asked for */
    GpuTimes submits_,arrivals_;                       /* of a submission's call; from asking for a surface's pages until they are the GPU's */
    struct GpuPinCounters {
        uint64_t new_surface_id=0;
        uint64_t repin_same_id=0;
        uint64_t repin_same_ptr=0;
        uint64_t pin_failures=0;
        GpuPinPhaseStats lock_wait{};
        GpuPinPhaseStats prepare{};
        GpuPinPhaseStats segments{};
        GpuPinPhaseStats map{};
        uint64_t pages_4k=0;
        uint64_t blocks_64k=0;
        uint64_t blocks_2m=0;
    } pin_stats_{};
    GpuSeenSurfaceIds seen_surface_ids_{};             /* bounded 512-ID seen set, under lock_ */
    uint32_t longest_[3]={};                           /* the longest submission's parts, us: its place in the line, the marks, the ring */
    uint32_t next_id_=1,ticks_=0,probed_=0,faults_=0;
    uint64_t wired_=0,surface_bytes_=0;                /* all pages the GPU holds, and the surfaces' part */
    uint64_t surface_use_seq_=0;                       /* monotonic LRU sequence stamped on surface use */
    uint64_t clock_zero_=0,clock_at_=0;                /* GpuPage::clock_zero, and when it was found */
    uint64_t clock_span_=0;                            /* between the last two pairs */
    int64_t clock_drift_=0;                            /* what the last pair changed */
    uint32_t clocks_=0;                                /* pairs so far */
    bool started_=false,lost_=false;

    GpuConnection *buried_=nullptr;                    /* unreferenced, to be freed outside lock_ */

    /* Suffix Locked: under lock_. */
    void dropLocked(GpuConnection *);
    void bury();
    uint64_t keptLocked() const;                       /* what of its reserve the render server has yet to take */
    IOReturn charge(uint64_t bytes,bool render_server);
    void refund(uint64_t bytes);
    GpuHandleEntry *entryLocked(GpuConnection *,uint64_t handle,unsigned kinds);
    uint64_t addHandleLocked(GpuConnection *,GpuHandleEntry::Kind,void *object);
    IOReturn addTimelineLocked(GpuConnection *,GpuTimeline *,GpuHandleEntry::Kind,uint64_t *handle,uint32_t *slot);
    void dropHandleLocked(GpuConnection *,GpuHandleEntry &);
    void dropViewLocked(GpuView *);
    void whenIdleLocked(GpuBuffer *);
    uint64_t doneUpTo(const GpuConnection *c) const {return c->first?c->first->serial-1:c->submitted;}
    GpuBuffer *newBuffer(GpuConnection *);
    IOReturn back(GpuBuffer *);                        /* wires and maps; the bytes are charged */
    void unback(GpuBuffer *);
    void destroy(GpuBuffer *);
    static size_t surfaceBucket(const void *p);
    GpuSurface *findSurfaceLocked(const void *surface) const;
    GpuSurface *findSurfaceOrWatchLocked(const void *key) const;
    void insertSurfaceLocked(GpuSurface *);
    void unlinkSurfaceLocked(GpuSurface *,GpuSurface **at);
    IOReturn importSurface(GpuConnection *,void *task,uint32_t id,GpuBoCreated *);
    void askLocked(GpuSurface *,bool render_server,bool urgent=false);
    void wakeWorkerLocked();
    uint64_t softSurfaceCapLocked() const;
    uint64_t orphanSurfaceCap() const;
    bool underPressureLocked() const;
    bool hasOpenConnectionLocked() const;
    IOReturn pin(GpuSurface *,uint64_t *lock_wait_abs=nullptr);
    void unpin(GpuSurface *);
    void destroy(GpuSurface *);
    static GpuJob *newJob(size_t ibs,size_t surfaces,size_t waits,size_t signals);
    static void deleteJob(GpuJob *);
    IOReturn resolveLocked(GpuConnection *,GpuJob *,const GpuSubmit &,const uint8_t *arrays);
    /* The line: jobs that come to run whatever any program does from now on, in the order in which that became certain. Only what is in it
     * holds others up. Both return the jobs to be marked. */
    GpuJob *lineUpLocked(GpuJobList &);
    GpuJob *skipLocked(GpuConnection *,const GpuTimeline *queue);
    void mark(GpuJob *);
    void prepareSurfaceCache(GpuJob *);
    bool letGoLocked(GpuJob *);
    bool retireLocked(GpuJob *);
    void drive();
    void probe();
    void work(unsigned slot);
    bool giveBack(bool reclaim=false);
    void sweep(bool reclaim=false);
    IOReturn waitMoment(const GpuMoment &,uint64_t deadline,GpuRun *run);
    static void sweepCall(void *self,void *);
    static void workCall(void *self,void *);
    /* deadline: mach_absolute_time, UINT64_MAX for none. ready() is looked at once the thread is counted and about to sleep, so a wake in
     * between is not lost. Aborted when *closed or the GPU is gone. Signals end only a program's own waits, those with closed: nobody
     * calls the others again. */
    template<class Ready> IOReturn sleep(uint32_t *waiting,const bool *closed,uint64_t deadline,Ready ready);
};

/* A wait also publishes what the ring finished itself, in case the fence interrupt is off or got lost. With an idle GPU it looks at nothing
 * but its deadline: tick() finds a completion no interrupt told of. */
template<class Ready> IOReturn GpuDevice::sleep(uint32_t *waiting,const bool *closed,uint64_t deadline,Ready ready)
{
    if(ready())return kIOReturnSuccess;
    const GpuServices &services=config_.services;
    __atomic_fetch_add(waiting,1,__ATOMIC_SEQ_CST);
    IOReturn status=kIOReturnTimeout;
    for(bool interrupted=false;!interrupted;) {
        const bool polled=services.polled(services.context);
        if(polled)retired();
        const uint64_t now=a830Now();
        const uint64_t slice=!polled && !scheduler_.running()?UINT64_MAX:
            now+a830NsToAbs(uint64_t(polled?GPU_FENCE_POLL_SLICE_US:gpuFenceWaitSliceUs())*1000);
        int result=a830AssertWait(waiting,slice<deadline?slice:deadline,closed!=nullptr,deadline<slice && !closed);
        scheduler_.complete();
        const bool left=closed && __atomic_load_n(closed,__ATOMIC_ACQUIRE),done=ready();
        if(left || done || lost() || now>=deadline) {
            if(result==A830WaitWaiting)a830ClearWait();
            status=left?kIOReturnAborted:done?kIOReturnSuccess:lost()?kIOReturnAborted:kIOReturnTimeout;
            break;
        }
        if(result==A830WaitWaiting)result=a830Block();
        interrupted=result==A830WaitInterrupted;
    }
    __atomic_fetch_sub(waiting,1,__ATOMIC_SEQ_CST);
    return status;
}
#endif
