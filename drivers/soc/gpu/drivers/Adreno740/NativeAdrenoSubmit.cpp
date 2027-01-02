/* SPDX-License-Identifier: MIT */
#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoFenceSeq.h"
#include "AdrenoPM4.h"
#include "../../MuyuGpuFrameTrace.h"
#include <IOKit/IOLib.h>

/* CP_INDIRECT_BUFFER is opcode 0x3f with a 3-word payload: 64-bit GPU address
 * and IB_SIZE in dwords (bits 0..19), exactly as the pinned adreno_pm4.xml
 * domain states and Linux msm_gem_submit.c converts the userspace byte size. */
enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,
    SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,SubmitMaxIbBytes=0xfffffu*4u,
    SubmitAuditBytes=256u*1024u};   /* IB bytes the write-combine audit compares per submission */
extern "C" {volatile uint32_t native_adreno_coherence[8];}
/* IBs per submission: [0] submissions, [1] IBs, [2] the most in one, [3] submissions with more than 16 (one frame was several before). */
extern "C" {volatile uint32_t native_adreno_submit_ibs[4];}
/* The submission (1-based count) at which the write-combine audit found a dirty IB line or failed; 0 = never. */
extern "C" {volatile uint32_t native_adreno_wc_distrusted;}
/* The write-combine audit before each submission while trusted: [0] submissions audited, [1] IB lines compared, [2] dirty lines,
 * [3] stale clean lines, [4] the last audit failure (any failure also ends the trust), [5] pages found back at the default attribute
 * and write-combined again. */
extern "C" {volatile uint32_t native_adreno_wc_audit[6];}
/* Spot-check dirty WC BO recoveries: [0] BO reassert attempts triggered by dirty spot-check, [1] pages reset to WC. */
extern "C" {volatile uint32_t native_adreno_wc_reassert_hits[2];}
/* Fence waits: [0] calls, [1] timeouts, [2] the fence of the last timed-out wait, [3] the fence value the GPU had written then, [4] the newest fence handed out,
 * [5] the newest completed, [6] waits for a fence no job holds (observeFence path), [7] the last fence refused as never submitted. */
extern "C" {volatile uint32_t native_adreno_fence_wait[8];}
/* The CP's state once a fence stopped advancing (NativeAdrenoRing::stallState): [0] the fence, [1] the timed-out waits of it so far, then
 * the ring's words. Taken at the 10th and again at the 1000th timed-out wait of the fence that is the next to complete. native_adreno_stall_mem
 * holds, from the same moment, the SMMU context's FSR, FAR (lo, hi) and FSYNR0, then for the BR IB1, the BV IB1 and the BV IB2 17 words: the
 * dword index in the IB where the 16 words that follow start (the IB1s are found from the ring packet before each read pointer, so the index
 * counts from the IB's start; for the BV IB2 only the fetch address is known and the index is 0xffff0000 + words before it), then the words.
 * The last 4: the map handle that was next when the stalled job was submitted, then the handles of the mappings under the BR IB1, the BV IB1
 * and the BV IB2 (0: unmapped). A handle at or above the first was mapped after the submission: its memory was freed and reused under the GPU. */
extern "C" {volatile uint32_t native_adreno_stall[2+NativeAdrenoRingStallWords];volatile uint32_t native_adreno_stall_mem[4+3*17+4];}
/* uke: the stalled job and what its address space says about the words BR stopped on (same moment as native_adreno_stall): [0] its fence,
 * [1] the submitting pid, [2] ring, [3] ring context, [4] IB count, [5] its VM's ASID, [6] 1 when its VM is the table the GPU runs after
 * the queued work, [7] ms since its submission; then for the BR IB1 fetch address and the BR IB2 fetch address each: the address (lo, hi),
 * the leaf descriptor (lo, hi), the level it was read at, the physical address it translates to (lo, hi) [8..14], [15..21]; [22] the
 * ring table the ring installs last (lo of TTBR0), [23] ASID of that table. native_adreno_stall_ib2 holds 17 words at the BR IB2 fetch
 * address as native_adreno_stall_mem holds the others. */
/* uke: IB ranges written back before submission: [0] ranges, [1] bytes, [2] the last failure. */
extern "C" {volatile uint32_t native_uke_ib_publish[3];}
/* uke: queued jobs of a hang's guilty process turned into a CP_NOP by the restart instead of replayed. */
extern "C" {volatile uint32_t native_uke_replay_skipped;}
/* uke: each IB's first word as the GPU reads it from DRAM, before the submission's cache maintenance and after: [0] IBs checked, [1] zero
 * before, [2] zero before and not after (it was in a CPU cache), [3] still zero after (the pages the GPU maps never got it), [4] BO kind
 * (NativeAdrenoVm::kindAt) of the first [2] case, [5] its pid, [6] its iova (lo), [7] kind of the first [3] case, [8] its pid, [9] its iova
 * (lo), [10] its size in bytes, [11] IBs whose word could not be read. boot-arg uke-gpu-wc-distrust=1: every VM maintains its
 * write-combined BOs on every submission (no trust in write-combining). */
extern "C" {volatile uint32_t native_uke_ib_zero[12];}
extern "C" int proc_selfpid(void);
extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);
extern "C" {volatile uint32_t native_adreno_stall_job[24];volatile uint32_t native_adreno_stall_ib2[17];volatile uint32_t native_adreno_preempt_nudges;}
/* Also at the snapshot: [0] the first ring index, then 48 ring words from 32 before the read pointer; each thread's SQE PC and packet
 * (BR pc, BR packet, BV pc, BV packet); and the BR IB1 window of native_adreno_stall_mem read as the GPU translates it: [0] its first
 * dword index, then 16 words from DRAM at the physical addresses the job's tables give (0xdeadbeef: no valid leaf, 0xdeadbee1: no DRAM read). */
extern "C" {volatile uint32_t native_adreno_stall_ring[1+48];volatile uint32_t native_adreno_stall_sqe[4];volatile uint32_t native_adreno_stall_gpuview[1+16];}
/* 16 words of the IB at start, from 12 dwords before the dword the thread has reached (size minus what remains). */
static void peekIb(const NativeAdrenoVm *vm,uint64_t start,uint32_t size,uint32_t remaining,volatile uint32_t *slot)
{
    uint32_t words[16]={};
    const uint32_t reached=remaining<=size?size-remaining:0,first=reached>12?reached-12:0;
    if(vm->peekWordsUncached(start+4ull*first,words,16))for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
    slot[0]=first;
    for(unsigned i=0;i<16;++i)slot[1+i]=words[i];
}
/* 16 words around a fetch address whose IB start is unknown: from 12 words before it, or nearer when that crosses into no buffer. */
static void peekFetch(const NativeAdrenoVm *vm,uint64_t fetch,volatile uint32_t *slot)
{
    uint32_t words[16]={},before=12;
    while(before && vm->peekWordsUncached(fetch-4*before,words,16))before-=4;
    if(!before && vm->peekWordsUncached(fetch,words,16))for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
    slot[0]=0xffff0000u+before;
    for(unsigned i=0;i<16;++i)slot[1+i]=words[i];
}
static uint32_t stall_fence,stall_timeouts,stall_stage;   /* stage: 0 none yet, 1 write pointer given again, 2 translations dropped, 3 bus drained */
static uint64_t stall_began_us,stall_last_us;   /* the fence's first and latest timed-out wait */
/* How long fences stayed pending from their first timed-out wait to their last: [i] under 1 << i ms for i < 7, [7] 64 ms or more. */
extern "C" {volatile uint32_t native_adreno_fence_pending[8];}
/* What the stall handler tried: [0] attempts, [1] the fence of the last attempt, [2] attempts after which that fence completed, [3] the
 * timed-out waits that fence had seen when it did. */
/* [4] bus drains, [5] client halt acknowledge, [6] arbiter halt acknowledge, [7] the fence of the last drain, [8] drains after which that fence completed */
extern "C" {volatile uint32_t native_adreno_unstick[15];}
/* The IBs of the last submissions: [slot] fence, iova low/high, bytes, then the first 28 dwords of the first IB (read as the kernel maps it). */
extern "C" {volatile uint32_t native_adreno_ib_log[4][4+28];volatile uint32_t native_adreno_ib_log_count;}
extern "C" volatile uint32_t native_adreno_table_switches[8];
/* Where the last recover() stopped: [0] the step (1 fence read, 2 restart hook, 3 table write, 4 nop encode, 5 replay vm, 6 replay submit), [1] the IOReturn or value there, [2] fence, [3] last submitted. */
extern "C" {volatile uint32_t native_adreno_recover_trace[4];}
/* The jobs' timeline (the newest native_adreno_tl_cap retired, allocated at attach): [0] fence | indirect buffers << 32 | ring status << 58, [1] submit
 * time (us), [2] the CP's always-on counter before the job's buffers, [3] after them (19.2 MHz ticks; 0 when not stamped), [4] GPU level at submit |
 * the submitting pid << 32, [5] when the driver saw the job retired (us, the submission clock), [6] ring | (priority + 1) << 4 | GPU role << 8 |
 * ring the CP ran at submit << 16 | switch in flight << 20 | restarts that replayed it << 24, [7] when it was last replayed (us, 0 never).
 * native_adreno_tl_count is the total. */
/* sheng-diag=1, set by the service before any client attaches: the driver's diagnostics (the jobs' timeline, the CP stamps) run only then. */
extern "C" {volatile uint32_t native_adreno_diag;}
extern "C" {volatile uint64_t (*native_adreno_tl)[8]=nullptr;volatile uint32_t native_adreno_tl_cap=0;volatile uint32_t native_adreno_tl_count;}
/* The stall handler's actions (the newest 32): [0] time (us), [1] fence, [2] event (1 write pointer given again and translations dropped, 3 bus drain,
 * 4 snapshot, 0 the stall ended) | timed-out waits << 8, [3] time the fence had been pending (us), [4] read and write pointer before | after << 32 for
 * events 1 and 3, [5] client queue, [6] the job's first buffer handle | its buffer count << 48, [7] the sequence number. */
extern "C" {volatile uint64_t native_adreno_stall_log[32][8];volatile uint32_t native_adreno_stall_log_count;}
extern "C" volatile uint32_t native_gpu_dcvs[18] __attribute__((weak_import));
static inline uint32_t fenceNewer(uint32_t a,uint32_t b)
{
    if(!a)return b;
    if(!b)return a;
    return NativeAdrenoFenceAfter(a,b)?a:b;
}
/* Whether a is strictly older than b, treating 0 as the "nothing retired yet" floor below any live fence. */
static inline bool fenceOlderOrZero(uint32_t a,uint32_t b)
{
    if(a==b)return false;
    if(!a)return true;
    if(!b)return false;
    return NativeAdrenoFenceAfter(b,a);
}
/* Predecessor of a live nonzero fence, preserving 0 before the first wrap and skipping 0 across UINT32_MAX -> 1. */
static inline uint32_t fencePredecessor(uint32_t fence,uint32_t ref)
{
    if(!fence)return 0u;
    if(fence==1u && !ref)return 0u;
    return NativeAdrenoFenceBack(fence,1u);
}
IOReturn NativeAdrenoSubmit::poison(uint32_t reason)
{
    if(!poisoned_ || poison_reason_==PoisonNone)
        poison_reason_=reason?reason:PoisonUnknown;
    poisoned_=true;
    recovering_=false;
    publishLocklessState();
    return kIOReturnIOError;
}
void NativeAdrenoSubmit::publishLocklessState()
{
    /* Compute the entire snapshot BEFORE opening the seqlock write window so the odd-sequence window
     * is only a handful of relaxed stores (~few nanoseconds), never a loop over jobs_. */
    LocklessFenceState s{};
    s.active=attached_ && !poisoned_;
    s.recovering=recovering_ && attached_ && !poisoned_;
    s.frozen_issued=recover_frozen_issued_;
    s.frozen_retired=recover_frozen_retired_;
    s.ring_count=ring_count_>2?2:ring_count_;
    uint32_t issued=fence_issued_;
    for(unsigned i=0;i<s.ring_count;++i) {
        const uint32_t last=rings_[i]?rings_[i]->lastSubmitted():0;
        s.ring_last[i]=last;
        issued=fenceNewer(issued,last);
    }
    s.issued=issued;
    for(const auto &job:jobs_) {
        if(!job.active || job.ring>=s.ring_count)continue;
        const unsigned r=job.ring;
        if(s.pending_count[r]==0) {
            s.oldest_pending[r]=job.fence;
            s.newest_pending[r]=job.fence;
        } else {
            if(NativeAdrenoFenceAfter(s.oldest_pending[r],job.fence))s.oldest_pending[r]=job.fence;
            if(NativeAdrenoFenceAfter(job.fence,s.newest_pending[r]))s.newest_pending[r]=job.fence;
        }
        ++s.pending_count[r];
    }
    const uint32_t seq=__atomic_load_n(&fence_seq_,__ATOMIC_RELAXED);
    __atomic_store_n(&fence_seq_,seq+1,__ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    __atomic_store_n(&lockless_.issued,s.issued,__ATOMIC_RELAXED);
    __atomic_store_n(&lockless_.ring_count,s.ring_count,__ATOMIC_RELAXED);
    for(unsigned i=0;i<2;++i) {
        __atomic_store_n(&lockless_.ring_last[i],s.ring_last[i],__ATOMIC_RELAXED);
        __atomic_store_n(&lockless_.pending_count[i],s.pending_count[i],__ATOMIC_RELAXED);
        __atomic_store_n(&lockless_.oldest_pending[i],s.oldest_pending[i],__ATOMIC_RELAXED);
        __atomic_store_n(&lockless_.newest_pending[i],s.newest_pending[i],__ATOMIC_RELAXED);
    }
    __atomic_store_n(&lockless_.frozen_issued,s.frozen_issued,__ATOMIC_RELAXED);
    __atomic_store_n(&lockless_.frozen_retired,s.frozen_retired,__ATOMIC_RELAXED);
    __atomic_store_n(&lockless_.active,s.active,__ATOMIC_RELAXED);
    __atomic_store_n(&lockless_.recovering,s.recovering,__ATOMIC_RELAXED);
    __atomic_store_n(&fence_seq_,seq+2,__ATOMIC_RELEASE);
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::find(uint32_t fence)
{
    if(fence)for(auto &job:jobs_)if(job.active && job.fence==fence)return &job;
    return nullptr;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::free()
{
    for(auto &job:jobs_)if(!job.active)return &job;
    Job **items=IONewData(Job *,jobs_.count+1);
    Job *job=items?new Job:nullptr;
    if(!job) {if(items)IODeleteData(items,Job *,jobs_.count+1);return nullptr;}
    for(size_t i=0;i<jobs_.count;++i)items[i]=jobs_.items[i];
    items[jobs_.count]=job;
    if(jobs_.items)IODeleteData(jobs_.items,Job *,jobs_.count);
    jobs_.items=items;++jobs_.count;
    return job;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,NativeAdrenoRing *ring)
{
    if(attached_ || poisoned_ || vm_ || ring_)return kIOReturnBusy;
    if(!vm || !ring || vm->poisoned() || ring->poisoned())return kIOReturnBadArgument;
    vm_=vm;ring_=ring;rings_[0]=ring;ring_count_=1;attached_=true;stats_={};table_vm_=vm;
    vm_->setGlobalImportIndex(&global_imports_);
    last_retired_fence_[0]=last_retired_fence_[1]=0;last_retire_us_[0]=last_retire_us_[1]=0;
    retire_from_irq_=false;retire_source_=RetireSourceOther;
    if(!native_adreno_tl && native_adreno_diag) {   /* the jobs' timeline is a diagnostic (sheng-diag=1) */
        const uint32_t cap=16384;
        volatile uint64_t (*memory)[8]=(volatile uint64_t (*)[8])IOMallocZero(sizeof(uint64_t)*8*cap);
        if(memory) {native_adreno_tl=memory;native_adreno_tl_cap=cap;}
    }
    fence_issued_=ring->lastSubmitted();
    publishLocklessState();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::setTableSwitching(unsigned mode,IOReturn (*write)(void *,uint64_t),void *cookie)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(mode>2 || (mode && !write) || outstanding())return kIOReturnBadArgument;
    table_mode_=mode;write_table_=write;table_cookie_=cookie;table_vm_=vm_;
    for(unsigned i=0;i<ring_count_;++i) {
        if(mode==2)ring(i)->tableInstalled(vm_->ttbr0());
        if(preemption() && ring(i)->resetExecutedTable(vm_->ttbr0()))return poison();
    }
    return kIOReturnSuccess;
}
/* Makes vm the table the GPU runs for the next submission. Mode 1: once every earlier job has finished, the CPU writes TTBR0 (the bank
 * caches translations per ASID, so the switch needs no TLB operation). Mode 2: the ring's next prologue carries the switch, which the CP
 * runs after every earlier submission. */
IOReturn NativeAdrenoSubmit::useVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,unsigned index)
{
    if(!table_mode_)return kIOReturnSuccess;
    if(table_mode_==2) {ring(index)->useTable(vm->ttbr0());table_vm_=vm;return kIOReturnSuccess;}
    if(vm==table_vm_)return kIOReturnSuccess;
    if(!clock)return kIOReturnBadArgument;
    IOReturn status=waitAll(clock,2000000);
    if(status)return status;
    status=write_table_(table_cookie_,vm->ttbr0());
    if(status)return poison();
    native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;
    table_vm_=vm;return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!vm || vm==vm_)return kIOReturnBadArgument;
    IOReturn status=waitAll(clock,timeout_us);
    if(status)return status;
    /* Serialize against any in-flight CP preemption switch before touching CB0 TTBR0 so CPU TTBR0 writes
     * never race the CP's SMMU_INFO restore. */
    if(preemption() && preempt_.inFlight()) {
        uint64_t (*const now_fn)(void *)=clock && clock->now_us?clock->now_us:(preempt_setup_.now?preempt_setup_.now:clock_now_);
        void *const now_cookie=clock && clock->now_us?clock->cookie:(preempt_setup_.now?preempt_setup_.clock:clock_cookie_);
        const uint64_t start=now_fn?now_fn(now_cookie):0;
        for(uint32_t polls=0;preempt_.inFlight() && !preempt_dead_;++polls) {
            driveSwitch(clock);
            if(!preempt_.inFlight() || preempt_dead_)break;
            if((now_fn && now_fn(now_cookie)-start>=timeout_us) || polls>=timeout_us)
                return kIOReturnTimeout;
            if(clock && clock->idle) {
                if(clock->idle(clock->cookie))return kIOReturnTimeout;
            } else {
                IODelay(1);
            }
        }
        if(preempt_.inFlight())return kIOReturnTimeout;
    }
    bool used=table_vm_==vm;
    for(unsigned i=0;i<ring_count_;++i) {
        used=used || ring(i)->table()==vm->ttbr0();
        uint64_t exec=0;
        if(preemption() && ring(i)->executedTable(&exec)==kIOReturnSuccess && exec==vm->ttbr0())used=true;
    }
    if(!used)return kIOReturnSuccess;
    /* The GPU is idle and every queued switch has run: the CPU puts the default table back. */
    status=write_table_?write_table_(table_cookie_,vm_->ttbr0()):kIOReturnNotReady;
    if(status)return poison();
    native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;
    for(unsigned i=0;i<ring_count_;++i) {
        if(table_mode_==2)ring(i)->tableInstalled(vm_->ttbr0());
        if(preemption()) {
            if(ring(i)->resetExecutedTable(vm_->ttbr0()))return poison();
            if(preempt_setup_.pages.smmu_cpu[i])
                (void)NativeAdrenoPreempt::writeSmmuInfo(preempt_setup_.pages.smmu_cpu[i],
                    vm_->ttbr0(),uint32_t(vm_->ttbr0()>>48),0);
        }
    }
    table_vm_=vm_;return kIOReturnSuccess;
}
/* The two rings share one fence numbering: the fence's low bits name its ring in a table the switch fills as each ring issues
 * (FenceMap entries; a fence is 32 bits, so the table is indexed by its low bits and checked against the fence it holds). Fences of
 * the first ring alone (no preemption) go to it without a lookup. */
void NativeAdrenoSubmit::noteFence(uint32_t fence,uint8_t index)
{
    const uint32_t slot=fence&(FenceMap-1);
    fence_tag_[slot]=fence;fence_ring_[slot]=index;
}
NativeAdrenoRing *NativeAdrenoSubmit::ringOfFence(uint32_t fence) const
{
    if(!preemption())return rings_[0];
    for(const auto &job:jobs_)if(job.active && job.fence==fence)return rings_[job.ring];
    if(!fence_tag_)return nullptr;
    const uint32_t slot=fence&(FenceMap-1);
    if(fence_tag_[slot]==fence) {
        const uint8_t index=fence_ring_[slot];
        return index<ring_count_?rings_[index]:rings_[0];
    }
    /* Older than the table: the fence still names its ring by which ring issued it last (each ring's numbers rise). */
    const uint32_t last0=rings_[0]->lastSubmitted();
    if(last0 && NativeAdrenoFenceAtOrAfter(last0,fence))return rings_[0];
    return ring_count_>1?rings_[1]:rings_[0];
}
uint32_t NativeAdrenoSubmit::ringIndexForFence(uint32_t fence) const
{
    if(!preemption() || ring_count_<2)return 0u;
    NativeAdrenoRing *const r=ringOfFence(fence);
    return (r && r==rings_[1])?1u:0u;
}
/* The ring a submission of this priority goes to: high (0), normal-high (4) and real-time (5) to the first, the rest (including unset -1)
 * to the second. A ring alone takes everything. */
unsigned NativeAdrenoSubmit::ringForPriority() const
{
    if(!preemption() || preempt_dead_ || table_mode_!=2)return 0;
    /* Mode 2 separates normal/unset work (e.g. background daemons) from requested high priorities (0, 4, 5). */
    const int32_t p=next_priority_;
    return p<0 || p==2 || p==3 || (preempt_setup_.mode>=2 && p==1)?1:0;
}
const NativeAdrenoSubmit::Job *NativeAdrenoSubmit::pendingOn(unsigned index)
{
    NativeAdrenoRing *const r=ring(index);
    uint32_t done=0;
    if(!r || r->fenceValue(&done))return nullptr;
    const Job *first=nullptr;
    for(const auto &job:jobs_)
        if(job.active && job.ring==index && (!done || NativeAdrenoFenceAfter(job.fence,done)) &&
           (!first || NativeAdrenoFenceAfter(first->fence,job.fence)))first=&job;
    return first;
}
/* Switch by requested priority. Queue FIFO is preserved at submission; explicit cross-queue waits are resolved by the client.
 * IB handles describe command storage, not the resources it accesses, so they cannot prove dependencies. */
void NativeAdrenoSubmit::driveSwitch(const NativeAdrenoRingClock *clock)
{
    (void)clock;
    if(!preemption())return;
    if(preempt_dead_)return;
    /* A switch the interrupt saw finish (or that finished while its handler could not take the lock) is taken first. */
    if(preempt_.inFlight()) {
        if(!completeSwitch()) {
            /* The CP never finished a switch: no more are tried (the restart in recover() brings the CP back). */
            if(preempt_.timedOut(PreemptSwitchTimeoutUs)) {
                uint32_t progress[6]={};
                (void)ring(0)->progressState(progress);
                preempt_.noteTimeout(progress);
                markPreemptDead(2);
                return;
            }
            /* An MMIO STOP written just as the SQE finishes a ring and parks in waitin (RPTR == WPTR, RBBM_STATUS == 1) may
             * miss the STOP edge or stall in L1; re-arm STOP with a clean 0 -> cntl rising edge (escalating L1 -> L0) and nudge yield. */
            if(preemptNudgeEnabled() && preempt_nudges_<PreemptNudgeMax) {
                const uint32_t threshold=preempt_nudges_==0?PreemptNudgeFirstUs:(PreemptNudgeSecondUs*preempt_nudges_);
                uint32_t hw_wptr=0;
                if(preempt_.timedOut(threshold) && preempt_.idleStuck(&hw_wptr)) {
                    NativeAdrenoRing *const loaded=ring(preempt_.loaded());
                    const uint32_t attempt=preempt_nudges_;
                    ++preempt_nudges_;
                    static const uint32_t kRearmCntl[4]={0x341u,0x101u,0x001u,0x341u};
                    (void)preempt_.rearm(kRearmCntl[attempt&3u]);
                    if(loaded && loaded->nudgePreemptYield(hw_wptr)==kIOReturnSuccess)
                        native_adreno_preempt_nudges=native_adreno_preempt_nudges+1;
                }
            }
            return;
        }
    }
    const uint32_t loaded=preempt_.loaded();
    const uint64_t now=clock_now_?clock_now_(clock_cookie_):0;
    if(loaded==1 && now && now<low_slice_until_ && pendingOn(1)) {
        if(ring_budget_on_)ring_budget_stats_.slice_deferrals=ring_budget_stats_.slice_deferrals+1;
        return;
    }
    /* Ring 0 is the high ring: while it has work the CP does not leave it for the low ring, and it takes the CP back from the low ring as
     * soon as it has some. The low ring's work still gets the GPU when the high ring is idle, and after it has waited PreemptAgingUs. */
    const Job *const high=pendingOn(0);
    for(unsigned i=0;i<ring_count_;++i) {
        if(i==loaded)continue;
        /* When refcounted OOB is active (IFPC), return cleanly to Ring 0 once Ring 1 drains idle so OOB releases and IFPC resumes. */
        const bool idle_return=(i==0 && loaded==1 && !pendingOn(1) && preempt_.hasOob());
        /* The oldest job waiting on `i` (one the ring's CP has not finished) and whether its buffers are clear of the running ring's. */
        const Job *const first=pendingOn(i);
        if(!first && !idle_return)continue;
        if(i!=0 && high) {
            const uint64_t since=first->submit_us>low_service_us_?first->submit_us:low_service_us_;
            if(!(now && since && now>since && now-since>preempt_aging_us_))continue;
        }
        /* The incoming ring's preemption record keeps what it was given at setup and what the CP saved into it when it switched the
         * ring out (read pointer, info, errno); only the write pointer the CP resumes at is given again before every switch. */
        NativeAdrenoRing *const incoming=ring(i);
        if(!incoming || !preempt_setup_.pages.record_cpu[i] || !preempt_setup_.pages.smmu_cpu[i])continue;
        /* Under IFPC (refcounted OOB installed), hold one OOB window BEFORE touching GX registers or Ring 0, and if Ring 0 was
         * idle (GX may have collapsed and wiped volatile SQE pseudo-registers), re-seed Ring 0's CP_SET_PSEUDO_REG + CP_SET_AMBLE
         * and wait for consumption before triggering 0 -> 1. */
        if(preempt_.hasOob()) {
            if(!preempt_.holdOob()) {
                preempt_.noteSkipped();
                markPreemptDead(1);
                return;
            }
            if(loaded==0 && i==1 && !high) {
                uint64_t (*const now_fn)(void *)=clock && clock->now_us?clock->now_us:(preempt_setup_.now?preempt_setup_.now:clock_now_);
                void *const now_cookie=clock && clock->now_us?clock->cookie:(preempt_setup_.now?preempt_setup_.clock:clock_cookie_);
                if(ring(0)->restorePreemptState(now_fn,now_cookie,PreemptSeedTimeoutUs)!=kIOReturnSuccess) {
                    preempt_.noteSkipped();
                    markPreemptDead(1);
                    return;
                }
            }
        }
        (void)incoming->writePreemptWptr(preempt_setup_.pages.record_cpu[i]);
        /* Restore the table at the saved CP position. Queued work may name a later VM. */
        uint64_t ttbr0=0;
        if(incoming->executedTable(&ttbr0)) {markPreemptDead(5);return;}
        (void)NativeAdrenoPreempt::writeSmmuInfo(preempt_setup_.pages.smmu_cpu[i],ttbr0,uint32_t(ttbr0>>48),0);
        if(preempt_.trigger(i,true)) {
            incoming->clearRestoreWptr();preempt_nudges_=0;
            aging_grant_=i==1 && high;
            if(i==0)ring_budget_stats_.high_preempts=ring_budget_stats_.high_preempts+1;
            else if(aging_grant_)ring_budget_stats_.aging_grants=ring_budget_stats_.aging_grants+1;
            else ring_budget_stats_.idle_drains=ring_budget_stats_.idle_drains+1;
            ring(0)->setCurrent(false);ring(1)->setCurrent(false);return;
        }
        /* The trigger itself refused (a register write failed): the second ring cannot be reached, so it is given up at once and the
         * jobs already queued on it are replayed by the restart the hang check asks for. */
        preempt_.noteSkipped();
        markPreemptDead(1);
        return;
    }
}
/* The interrupt's side: a completed switch makes its ring the loaded one and gives that ring's write pointer. */
bool NativeAdrenoSubmit::completeSwitch()
{
    if(!preemption() || preempt_dead_ || !preempt_.inFlight())return false;
    if(!preempt_.complete())return false;
    NativeAdrenoRing *const now=ring(preempt_.loaded());
    for(unsigned i=0;i<ring_count_;++i)ring(i)->setCurrent(false);
    if(!now) {markPreemptDead(6);return false;}
    preempt_nudges_=0;
    now->setCurrent(true);
    const bool restored=now->restorePending();
    if(now->restoreWptr()) {markPreemptDead(6);return false;}
    if(restored)preempt_.noteRestoredWptr();
    if(!preempt_.releaseKeepalive()) {markPreemptDead(7);return false;}
    if(preempt_.loaded()==1) {
        low_service_us_=clock_now_?clock_now_(clock_cookie_):0;
        if(aging_grant_ && low_service_us_) {
            low_slice_until_=low_service_us_+PreemptAgingSliceUs;
        } else if(ring_budget_on_ && ring_min_slice_us_>0 && low_service_us_) {
            /* V1 gpu-ring-budget: apply configurable Ring 1 minimum time slice (default 1.2 ms)
             * when Ring 0 is idle to curb ping-pong preemption thrashing. */
            low_slice_until_=low_service_us_+ring_min_slice_us_;
        } else {
            low_slice_until_=0;
        }
    }
    aging_grant_=false;
    return true;
}
bool NativeAdrenoSubmit::preemptIrq()
{
    if(!completeSwitch())return false;
    // Work arriving during the switch is reconsidered as soon as it completes.
    driveSwitch(nullptr);return true;
}
bool NativeAdrenoSubmit::fenceProgress(uint32_t *submitted,uint32_t *retired,uint32_t *rings)
{
    if(!attached_ || poisoned_ || !submitted || !retired)return false;
    uint32_t done[2]={},issued=fence_issued_;
    for(unsigned i=0;i<ring_count_;++i) {
        if(ring(i)->fenceValue(&done[i]))return false;
        issued=fenceNewer(issued,ring(i)->lastSubmitted());
    }
    uint32_t prefix=issued;
    for(const auto &job:jobs_)if(job.active && (!done[job.ring] || NativeAdrenoFenceAfter(job.fence,done[job.ring]))) {
        const uint32_t pred=fencePredecessor(job.fence,done[job.ring]);
        if(fenceOlderOrZero(pred,prefix))prefix=pred;
    }
    if(rings){rings[0]=done[0];rings[1]=done[1];}
    *submitted=issued;*retired=prefix;return true;
}
bool NativeAdrenoSubmit::fencePending(uint32_t fence)
{
    if(!attached_ || poisoned_ || !fence)return false;
    if(hasRetiringFenceAtOrBefore(fence))return true;
    const Job *const job=find(fence);
    /* Two rings: a fence without a job was retired (wait() succeeds at once) or never handed out (wait() refuses it). */
    if(preemption() && !job)return false;
    NativeAdrenoRing *const r=job?ring(job->ring):ringOfFence(fence);
    uint32_t done=0;
    if(!r || r->poisoned() || !r->lastSubmitted() || NativeAdrenoFenceAfter(fence,r->lastSubmitted()) || r->fenceValue(&done))return false;
    return !done || NativeAdrenoFenceAfter(fence,done);
}
bool NativeAdrenoSubmit::softwareProgress(uint32_t *submitted,uint32_t *retired,uint32_t *rings) const
{
    if(!attached_ || poisoned_ || !submitted || !retired)return false;
    uint32_t issued=fence_issued_;
    for(unsigned i=0;i<ring_count_;++i)
        issued=fenceNewer(issued,ring(i)->lastSubmitted());
    uint32_t prefix=issued;
    uint32_t rprefix[2]={issued,issued};
    for(const auto &job:jobs_) {
        if(!job.active)continue;
        if(!job.fence)return false;
        const uint32_t ref=job.ring<2u?last_retired_fence_[job.ring]:0u;
        const uint32_t pred=fencePredecessor(job.fence,ref);
        if(fenceOlderOrZero(pred,prefix))prefix=pred;
        if(job.ring<2u && fenceOlderOrZero(pred,rprefix[job.ring]))rprefix[job.ring]=pred;
    }
    if(rings){rings[0]=rprefix[0];rings[1]=rprefix[1];}
    *submitted=issued;*retired=prefix;return true;
}
bool NativeAdrenoSubmit::fenceProgressLockless(uint32_t *submitted,uint32_t *retired,uint32_t *rings) const
{
    if(!submitted || !retired)return false;
    for(unsigned attempt=0;attempt<4096;++attempt) {
        const uint32_t s1=__atomic_load_n(&fence_seq_,__ATOMIC_ACQUIRE);
        if(s1&1u) {
#if defined(__aarch64__)
            __asm__ volatile("yield":::"memory");
#endif
            continue;
        }
        LocklessFenceState snap{};
        snap.issued=__atomic_load_n(&lockless_.issued,__ATOMIC_RELAXED);
        snap.ring_count=__atomic_load_n(&lockless_.ring_count,__ATOMIC_RELAXED);
        for(unsigned i=0;i<2;++i) {
            snap.ring_last[i]=__atomic_load_n(&lockless_.ring_last[i],__ATOMIC_RELAXED);
            snap.pending_count[i]=__atomic_load_n(&lockless_.pending_count[i],__ATOMIC_RELAXED);
            snap.oldest_pending[i]=__atomic_load_n(&lockless_.oldest_pending[i],__ATOMIC_RELAXED);
            snap.newest_pending[i]=__atomic_load_n(&lockless_.newest_pending[i],__ATOMIC_RELAXED);
        }
        snap.frozen_issued=__atomic_load_n(&lockless_.frozen_issued,__ATOMIC_RELAXED);
        snap.frozen_retired=__atomic_load_n(&lockless_.frozen_retired,__ATOMIC_RELAXED);
        snap.active=__atomic_load_n(&lockless_.active,__ATOMIC_RELAXED);
        snap.recovering=__atomic_load_n(&lockless_.recovering,__ATOMIC_RELAXED);
        NativeAdrenoRing *const r0=snap.ring_count>0?__atomic_load_n(&rings_[0],__ATOMIC_RELAXED):nullptr;
        NativeAdrenoRing *const r1=snap.ring_count>1?__atomic_load_n(&rings_[1],__ATOMIC_RELAXED):nullptr;
        uint32_t done[2]={0,0};
        bool hw_ok=true;
        if(snap.active && !snap.recovering) {
            if(snap.ring_count>0)hw_ok=r0 && !r0->poisoned() && r0->fenceWordLockless(&done[0]);
            if(hw_ok && snap.ring_count>1)hw_ok=r1 && !r1->poisoned() && r1->fenceWordLockless(&done[1]);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2=__atomic_load_n(&fence_seq_,__ATOMIC_ACQUIRE);
        if(s1!=s2)continue;
        if(snap.recovering) {
            if(rings){rings[0]=snap.frozen_retired;rings[1]=snap.frozen_retired;}
            *submitted=snap.frozen_issued;*retired=snap.frozen_retired;
            return true;
        }
        if(!snap.active || !snap.ring_count || !hw_ok)return false;
        uint32_t prefix=snap.issued;
        for(unsigned i=0;i<snap.ring_count;++i) {
            uint32_t rprefix=snap.issued;
            if(snap.pending_count[i]>0) {
                if(!done[i] || NativeAdrenoFenceAfter(snap.newest_pending[i],done[i])) {
                    rprefix=(!done[i] || NativeAdrenoFenceAfter(snap.oldest_pending[i],done[i]))
                                ?fencePredecessor(snap.oldest_pending[i],done[i])
                                :done[i];
                }
            } else if(snap.ring_last[i] && (!done[i] || NativeAdrenoFenceAfter(snap.ring_last[i],done[i]))) {
                rprefix=done[i];
            }
            if(fenceOlderOrZero(rprefix,prefix))prefix=rprefix;
        }
        if(rings){rings[0]=done[0];rings[1]=done[1];}
        *submitted=snap.issued;*retired=prefix;
        return true;
    }
    return false;
}
bool NativeAdrenoSubmit::bothRingsFencesLockFree(uint32_t *r0_sub,uint32_t *r0_hw,uint32_t *r1_sub,uint32_t *r1_hw) const
{
    if(!r0_sub || !r0_hw || !r1_sub || !r1_hw)return false;
    for(unsigned attempt=0;attempt<4096;++attempt) {
        const uint32_t s1=__atomic_load_n(&fence_seq_,__ATOMIC_ACQUIRE);
        if(s1&1u) {
#if defined(__aarch64__)
            __asm__ volatile("yield":::"memory");
#endif
            continue;
        }
        const bool active=__atomic_load_n(&lockless_.active,__ATOMIC_RELAXED);
        const bool recovering=__atomic_load_n(&lockless_.recovering,__ATOMIC_RELAXED);
        const uint32_t count=__atomic_load_n(&lockless_.ring_count,__ATOMIC_RELAXED);
        const uint32_t s0=count>0?__atomic_load_n(&lockless_.ring_last[0],__ATOMIC_RELAXED):0;
        const uint32_t s1_last=count>1?__atomic_load_n(&lockless_.ring_last[1],__ATOMIC_RELAXED):0;
        NativeAdrenoRing *const r0=count>0?__atomic_load_n(&rings_[0],__ATOMIC_RELAXED):nullptr;
        NativeAdrenoRing *const r1=count>1?__atomic_load_n(&rings_[1],__ATOMIC_RELAXED):nullptr;
        uint32_t done[2]={0,0};
        bool hw_ok=true;
        if(active && !recovering) {
            if(count>0 && s0)hw_ok=r0 && !r0->poisoned() && r0->fenceWordLockless(&done[0]);
            if(hw_ok && count>1 && s1_last)hw_ok=r1 && !r1->poisoned() && r1->fenceWordLockless(&done[1]);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2=__atomic_load_n(&fence_seq_,__ATOMIC_ACQUIRE);
        if(s1!=s2)continue;
        if(!active || recovering || !hw_ok || (!s0 && !s1_last))return false;
        *r0_sub=s0;
        *r0_hw=s0?done[0]:0;
        *r1_sub=s1_last;
        *r1_hw=s1_last?done[1]:0;
        return true;
    }
    return false;
}
bool NativeAdrenoSubmit::displayFencesLockFree(uint32_t ws_fence,uint32_t *submitted,uint32_t *retired) const
{
    if(!submitted || !retired)return false;
    if(preemption()) {
        uint32_t r0_sub=0,r0_hw=0,r1_sub=0,r1_hw=0;
        if(bothRingsFencesLockFree(&r0_sub,&r0_hw,&r1_sub,&r1_hw) && r0_sub) {
            *submitted=(ws_fence && NativeAdrenoFenceAtOrAfter(r0_sub,ws_fence))?ws_fence:r0_sub;
            *retired=r0_hw;
            return true;
        }
    }
    uint32_t hw_sub=0,hw_ret=0;
    if(!fenceProgressLockless(&hw_sub,&hw_ret,nullptr))return false;
    *submitted=(ws_fence && hw_sub && NativeAdrenoFenceAtOrAfter(hw_sub,ws_fence))?ws_fence:hw_sub;
    *retired=hw_ret;
    return true;
}
bool NativeAdrenoSubmit::surfaceFenceProgress(uint64_t first_pa,uint64_t mid_pa,uint64_t last_pa,NativeAdrenoSurfaceFenceInfo *info)
{
    if(!info)return false;
    *info={};
    if(!fenceProgress(&info->global_submitted,&info->global_retired,info->ring_done))return false;
    info->recovery_epoch=recoveryEpoch();
    if(preemption())info->flags|=(1u<<3);
    for(const auto &job:jobs_) {
        if(!job.active || job.ring>=2u)continue;
        if(!job.retiring && info->ring_done[job.ring] && NativeAdrenoFenceAtOrAfter(info->ring_done[job.ring],job.fence))continue;
        bool match=false;
        if(!job.writes_complete || !first_pa) {
            match=true;
            info->flags|=(1u<<0);
        } else {
            for(uint8_t k=0;k<job.write_count;++k) {
                const NativeAdrenoWriteTarget &w=job.writes[k];
                if(w.first_pa==first_pa || (mid_pa && w.mid_pa==mid_pa) || (last_pa && w.last_pa==last_pa)) {
                    match=true;
                    break;
                }
            }
        }
        if(match) {
            info->flags|=(job.ring==0?(1u<<1):(1u<<2));
            uint32_t &t=info->surf_target[job.ring];
            if(!t || NativeAdrenoFenceAfter(job.fence,t))t=job.fence;
        }
    }
    return true;
}
bool NativeAdrenoSubmit::scanoutFenceRing(uint32_t fence,uint32_t &ring_out) const
{
    if(!attached_ || poisoned_ || !fence)return false;
    ring_out=ringIndexForFence(fence);
    return true;
}
bool NativeAdrenoSubmit::scanoutFenceProgress(uint32_t fence,uint32_t ring_idx,bool &complete)
{
    complete=false;
    if(!attached_ || poisoned_ || !fence || ring_idx>=ring_count_)return false;
    NativeAdrenoRing *const r=ring(ring_idx);
    uint32_t done=0;
    if(!r || r->poisoned() || r->fenceValue(&done))return false;
    complete=!hasRetiringFenceAtOrBefore(fence) && NativeAdrenoFenceAtOrAfter(done,fence);
    return true;
}
IOReturn NativeAdrenoSubmit::setPreemption(NativeAdrenoRing *high,NativeAdrenoRing *low,const PreemptSetup &setup,bool on)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(outstanding())return kIOReturnBusy;
    if(!on) {
        if(preempt_.attached()) {
            if(preempt_.inFlight())return kIOReturnBusy;
            (void)preempt_.detach();
        }
        preempt_on_=false;ring_count_=1;rings_[1]=nullptr;preempt_nudges_=0;publishLocklessState();return kIOReturnSuccess;
    }
    if(!high || !low || high==low)return kIOReturnBadArgument;
    if(!high->preemption() || !low->preemption())return kIOReturnBadArgument;
    for(unsigned i=0;i<NativeAdrenoPreemptRingCount;++i)
        if(!setup.pages.record_cpu[i] || !setup.pages.smmu_cpu[i] ||
           !setup.pages.record[i] || !setup.pages.smmu_info[i])return kIOReturnBadArgument;
    if(!fence_tag_)fence_tag_=static_cast<uint32_t *>(IOMallocZero(sizeof(uint32_t)*FenceMap));
    if(!fence_ring_)fence_ring_=static_cast<uint8_t *>(IOMallocZero(FenceMap));
    if(!fence_tag_ || !fence_ring_)return kIOReturnNoMemory;
    /* Each ring's SMMU info and record, filled once here (the switch rewrites them before every move). */
    for(unsigned i=0;i<NativeAdrenoPreemptRingCount;++i) {
        NativeAdrenoRing *const r=i==0?high:low;
        const uint64_t ttbr0=table_vm_->ttbr0();
        if(!NativeAdrenoPreempt::writeSmmuInfo(setup.pages.smmu_cpu[i],ttbr0,uint32_t(ttbr0>>48),0))return kIOReturnBadArgument;
        if(r->resetExecutedTable(ttbr0))return kIOReturnIOError;
        (void)r->writePreemptRecord(setup.pages.record_cpu[i]);
    }
    uint32_t aging=PreemptAgingDefaultUs;
    if(PE_parse_boot_argn("gpu-preempt-aging-us",&aging,sizeof aging)) {
        if(aging<PreemptAgingMinUs)aging=PreemptAgingMinUs;
        else if(aging>PreemptAgingMaxUs)aging=PreemptAgingMaxUs;
    }
    preempt_aging_us_=aging;preempt_nudges_=0;
    rings_[0]=high;rings_[1]=low;ring_count_=2;
    gpuTraceEvent(GpuTraceConfig,0,2,setup.mode,table_mode_,PreemptSwitchTimeoutUs,preempt_aging_us_,PreemptAgingSliceUs);
    high->setCurrent(true);low->setCurrent(false);
    preempt_setup_=setup;low_service_us_=low_slice_until_=0;aging_grant_=false;
    const IOReturn attached_preempt=preempt_.attach(&setup.io,setup.pages,0,setup.now,setup.clock);
    if(attached_preempt) {ring_count_=1;rings_[1]=nullptr;return attached_preempt;}
    preempt_on_=true;
    publishLocklessState();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::release(Job &job,bool acquire_imports)
{
    IOReturn status=kIOReturnSuccess;
    NativeAdrenoVm *vm=job.vm?job.vm:vm_;
    const bool isolatedClient=vm!=vm_ && vm->poisoned();
    if(!isolatedClient) {
        for(size_t i=0;i<job.count;++i) {
            IOReturn retired=vm->retireJobAfterCompletion(job.handles[i],job.fence);
            if(retired)status=retired;else ++stats_.references_retired;
        }
        if(status) {
            if(vm!=vm_ && vm->poisoned()) {
                static unsigned isolatedLogged=0;
                if(isolatedLogged<16) {
                    ++isolatedLogged;
                    IOLog("NativeAdrenoSubmit: isolated poisoned client vm asid=%u on retire fence=%u (global submit kept alive)\n",
                          vm->asid(),job.fence);
                }
            } else return poison();
        } else if(acquire_imports && vm->acquireImported()) {
            if(vm!=vm_ && vm->poisoned()) {
                static unsigned isolatedLogged=0;
                if(isolatedLogged<16) {
                    ++isolatedLogged;
                    IOLog("NativeAdrenoSubmit: isolated poisoned client vm asid=%u on acquire fence=%u (global submit kept alive)\n",
                          vm->asid(),job.fence);
                }
            } else return poison();
        }
    } else {
        /* A dead per-process VM must NEVER poison the global submit engine and kill WindowServer / all other clients. */
        static unsigned isolatedLogged=0;
        if(isolatedLogged<16) {
            ++isolatedLogged;
            IOLog("NativeAdrenoSubmit: retired job fence=%u of already-poisoned client vm asid=%u (isolated)\n",
                  job.fence,vm->asid());
        }
    }
    {
        uint64_t start=0,end=0;
        NativeAdrenoRing *r=ringOfFence(job.fence);
        const uint32_t stamped=r?r->timeline(job.fence,&start,&end):0;
        const uint8_t rg=job.ring<2?job.ring:0;
        const uint32_t prev_ret=last_retired_fence_[rg];
        if(job.fence && (prev_ret==0 || (int32_t)(job.fence-prev_ret)>0))
            last_retired_fence_[rg]=job.fence;
        const uint64_t retire_us=clock_now_?clock_now_(clock_cookie_):0;
        MUYU_GPU_TRACE(kErhaiTraceGpuRetire,job.fence,prev_ret,
                       encodeRetireTrace(retire_from_irq_,retire_source_,rg));
        if((stamped&0x1fu)==0x1fu && start!=0 && end>=start) {
            MUYU_GPU_TRACE(kErhaiTraceGpuHwSpan,job.fence,erhaiXoTicksToUsSat(end-start),
                           uint32_t(rg)|(stamped<<8));
        } else if(retire_us && job.submit_us) {
            const uint64_t base_us=(last_retire_us_[rg]>job.submit_us && last_retire_us_[rg]<retire_us)
                ?last_retire_us_[rg]:job.submit_us;
            const uint64_t dt_us=retire_us>base_us?(retire_us-base_us):0;
            if(dt_us) {
                MUYU_GPU_TRACE(kErhaiTraceGpuHwSpan,job.fence,
                               dt_us>UINT32_MAX?UINT32_MAX:uint32_t(dt_us),
                               uint32_t(rg)|(stamped<<8));
            }
        }
        if(retire_us)last_retire_us_[rg]=retire_us;
        gpuTraceEvent(GpuTraceRetire,job.owner,job.fence,job.queue,job.ring,job.submit_us,start,end,stamped,job.replays);
        if(native_adreno_tl_cap) {
            const uint32_t n=native_adreno_tl_count;volatile uint64_t *slot=native_adreno_tl[n&(native_adreno_tl_cap-1)];
            slot[0]=(uint64_t)job.fence|(uint64_t)job.count<<32|(uint64_t)stamped<<58;slot[1]=job.submit_us;
            slot[2]=start;slot[3]=end;slot[4]=(uint64_t)job.level|(uint64_t)(uint32_t)job.owner<<32;
            slot[5]=retire_us;
            slot[6]=(uint64_t)job.ring|(uint64_t)uint8_t(job.priority+1)<<4|(uint64_t)job.role<<8|(uint64_t)job.loaded<<16|
                (uint64_t)job.flight<<20|(uint64_t)job.replays<<24;
            slot[7]=job.replay_us;
            native_adreno_tl_count=n+1;
        }
    }
    static constexpr Job kEmptyJob{};
    job=kEmptyJob;
    publishLocklessState();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::detach()
{
    if(poisoned_ || outstanding() || (preempt_.attached() && preempt_.inFlight()))return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    if(preempt_.attached())(void)preempt_.detach();
    preempt_on_=false;
    if(vm_)vm_->setGlobalImportIndex(nullptr);
    attached_=false;vm_=nullptr;ring_=nullptr;rings_[0]=rings_[1]=nullptr;ring_count_=0;
    last_retired_fence_[0]=last_retired_fence_[1]=0;last_retire_us_[0]=last_retire_us_[1]=0;
    retire_from_irq_=false;retire_source_=RetireSourceOther;
    publishLocklessState();
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::queueOutstanding(uint64_t queue) const
{
    return rangeOutstanding(queue,1);
}
bool NativeAdrenoSubmit::rangeOutstanding(uint64_t first,uint64_t count) const
{
    for(const auto &job:jobs_)if(job.active && job.queue-first<count)return true;
    return false;
}
size_t NativeAdrenoSubmit::outstanding() const
{
    size_t count=0;for(const auto &job:jobs_)if(job.active)++count;return count;
}
IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence)
{
    return submit(nullptr,buffers,count,queue,fence,nullptr);
}
IOReturn NativeAdrenoSubmit::submit(NativeAdrenoVm *vm,const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence,const NativeAdrenoRingClock *clock)
{
    return submit(vm,buffers,count,queue,fence,clock,nullptr,0,false,false,false);
}
IOReturn NativeAdrenoSubmit::submit(NativeAdrenoVm *vm,const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence,const NativeAdrenoRingClock *clock,
    const NativeAdrenoVmManifestAccess *manifest,size_t manifest_count,
    bool has_manifest,bool manifest_complete,bool manifest_has_cpu_tags)
{
    if(!fence)return kIOReturnBadArgument;*fence=0;
    if(timing_on_)last_segs_={};
    if(!vm)vm=vm_;
    NativeAdrenoVm *const vm_=vm;   /* this submission's VM: every vm_ below is the job's own */
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    /* msm_ioctl_gem_submit refuses a VM a hang made unusable. */
    if(vm->unusable())return kIOReturnNotPermitted;
    if(!buffers || !count || count>SubmitMaxBuffers)return kIOReturnBadArgument;
    native_adreno_submit_ibs[0]=native_adreno_submit_ibs[0]+1;native_adreno_submit_ibs[1]=native_adreno_submit_ibs[1]+(uint32_t)count;
    if(count>native_adreno_submit_ibs[2])native_adreno_submit_ibs[2]=(uint32_t)count;
    if(count>16)native_adreno_submit_ibs[3]=native_adreno_submit_ibs[3]+1;
    /* Every buffer is validated against the live VM before any reference. */
    uint64_t *handles=scratch_handles_;size_t handle_count=0;
    uint32_t *words=scratch_words_;size_t word_count=0;
    static_assert(sizeof(scratch_words_)/sizeof(scratch_words_[0])>=SubmitMaxBuffers*(1+SubmitIbWords),"ring words");
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoSubmitBuffer &buffer=buffers[i];
        if(!buffer.handle || !buffer.bytes || (buffer.bytes&3) || buffer.bytes>SubmitMaxIbBytes)
            return kIOReturnBadArgument;
        uint64_t iova=0;size_t bytes=0;unsigned permissions=0;
        IOReturn status=vm_->describe(buffer.handle,&iova,&bytes,&permissions);
        if(status)return status;
        if(!(permissions&ArmSmmu4KRead) || buffer.iova<iova ||
            buffer.iova-iova>bytes || buffer.bytes>bytes-(buffer.iova-iova))return kIOReturnBadArgument;
        uint32_t header=0;
        if(AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&header)!=AdrenoPM4Success)
            return poison();
        words[word_count++]=header;
        words[word_count++]=(uint32_t)buffer.iova;
        words[word_count++]=(uint32_t)(buffer.iova>>32);
        words[word_count++]=(uint32_t)(buffer.bytes/4);
        bool known=false;
        for(size_t j=0;j<handle_count;++j)if(handles[j]==buffer.handle) {known=true;break;}
        if(!known)handles[handle_count++]=buffer.handle;
    }
    /* Never run publishMapped/publishManifest (dc cvac) or enqueue GPU DMA while any unlocked dc civac is in flight
     * (excludes cross-VM owned<->imported physical aliases as well as same-VM pinned mappings). */
    if(hasAnyRetiring() || vm_->hasPinnedConflict(manifest,manifest_count,manifest_complete,handles,handle_count))return kIOReturnBusy;
    struct ScopedRetireSource {
        uint8_t &slot;
        uint8_t prev;
        ScopedRetireSource(uint8_t &s,uint8_t next):slot(s),prev(s) {slot=next;}
        ~ScopedRetireSource() {slot=prev;}
    };
    IOReturn swept=kIOReturnSuccess;
    Job *job=nullptr;
    {
        ScopedRetireSource src(retire_source_,RetireSourceSubmit);
        const uint64_t t_r0=timing_on_?timing_now_():0;
        swept=retireCompleted(defer_submit_acquire_);
        if(!swept && defer_submit_acquire_ && outstanding()>=64) {
            last_segs_.retire_acq_sync=1;
            swept=retireCompleted(false);
        }
        if(!swept) {
            job=free();
            if(!job && defer_submit_acquire_) {
                last_segs_.retire_acq_sync=1;
                swept=retireCompleted(false);
                if(!swept)job=free();
            }
        }
        if(timing_on_)last_segs_.retire_sync=timing_now_()-t_r0;
        if(swept)return swept;
    }
    if(!job)return hasAnyRetiring()?kIOReturnBusy:kIOReturnNoMemory;
    for(size_t i=0;i<handle_count;++i) {
        IOReturn status=vm_->holdJob(handles[i]);
        if(status) {
            while(i) {vm_->retireJobAfterCompletion(handles[--i]);++stats_.references_retired;}
            return status;
        }
        ++stats_.references_held;
    }
    uint32_t value=0;
    /* int-070: the first IB word as the kernel's cacheable alias and DRAM see it before any maintenance, then DRAM after the CPU
     * caches over every mapped BO are cleaned and invalidated. The board shows the last submission's record on a stall. */
    uint32_t cached=~0u,before=~0u,ignored=0,after=~0u;
    /* Write-combined stores this CPU made before the call (the client's command words) complete before anything below. */
    __asm__ volatile("dsb sy":::"memory");
    /* int-098/099: with write-combined user BOs and no maintenance the CP stopped at the end of the first IB, as in int-065..069 when an
     * IB sat in a CPU cache. While write-combined BOs are trusted, every line of this submission's IBs is compared as a CPU cache and
     * DRAM hold it (bounded). A dirty line means a client view still caches its BOs: maintain every BO from now on, this submission
     * included (the audit already wrote the IB lines back; the rest of the BOs may hold more). */
    static int wc_distrust=-1,ib_check=0,ib_publish=0;
    if(wc_distrust<0) {
        unsigned v=0;PE_parse_boot_argn("uke-gpu-wc-distrust",&v,sizeof v);wc_distrust=v?1:0;
        /* uke: diagnostics only since patch 0008 fixed the zero fill (log M32: 115006 IBs, none zero). Each check maps and unmaps a page
         * per word (a TLB shootdown on every CPU), which slowed the whole system; the per-IB write-back found nothing left to write. */
        v=0;PE_parse_boot_argn("uke-gpu-ib-check",&v,sizeof v);ib_check=v?1:0;
        v=0;PE_parse_boot_argn("uke-gpu-ib-publish",&v,sizeof v);ib_publish=v?1:0;
    }
    if(wc_distrust && vm_->writeCombinedTrusted())vm_->distrustWriteCombined();
    enum {UkeIbCheck=32};
    uint32_t ib_before[UkeIbCheck];
    bool ib_read[UkeIbCheck];
    for(size_t i=0;i<count && i<UkeIbCheck && ib_check;++i)ib_read[i]=vm_->gpuWord(buffers[i].iova,&ib_before[i]);
    if(vm_->writeCombinedTrusted()) {
        /* int-100: the dirty IB page was back at XNU's default (cacheable) attribute. Write-combine every such page again first; the
         * pmap writes its lines back on the way, so the audit below should then find none. */
        uint32_t reset=0;
        IOReturn audited=vm_->reassertWriteCombined(&reset);
        native_adreno_wc_audit[5]=native_adreno_wc_audit[5]+reset;
        uint32_t lines=0,dirty=0,stale=0;size_t budget=SubmitAuditBytes;
        /* The re-assertion above is the correction and runs every time; the audit only detects. It found no dirty line in int-141's
         * 133798 nor in i566's 2765132 (1358 audits of every eighth submission, about 2 ms each under the publish lock, so every eighth
         * frame of every client waited), so only the first 16 submissions are compared now. */
        ++audit_tick_;
        const bool audit_now=vm_->auditDue();
        if(!audit_now)budget=0;
        for(size_t i=0;i<count && budget && !audited;++i) {   /* a failed re-assertion skips the audit and ends the trust */
            const size_t bytes=buffers[i].bytes<budget?(size_t)buffers[i].bytes:budget;
            audited=vm_->auditRange(buffers[i].iova,bytes,&lines,&dirty,&stale);budget-=bytes;
        }
        if(audit_now && audited!=kIOReturnUnsupported) {   /* no board hook (host): nothing to compare */
            native_adreno_wc_audit[0]=native_adreno_wc_audit[0]+1;
            native_adreno_wc_audit[1]=native_adreno_wc_audit[1]+lines;
            native_adreno_wc_audit[2]=native_adreno_wc_audit[2]+dirty;
            native_adreno_wc_audit[3]=native_adreno_wc_audit[3]+stale;
            if(audited)native_adreno_wc_audit[4]=audited;
        }
        if(dirty || (audited && audited!=kIOReturnUnsupported)) {
            vm_->distrustWriteCombined();
            native_adreno_wc_distrusted=native_adreno_coherence[0]+1;
        }
    }
    /* The coherence sample reads the first IB's word through a fresh uncached mapping before and after the publication: every 64th
     * submission only (two such mappings per submission were CPU time on every frame). */
    static uint32_t coherence_turn;
    const bool sample=!(coherence_turn++&63);
    if(sample)(void)vm_->sampleWord(buffers[0].iova,&cached,&before);
    const uint64_t t_p0=timing_on_?timing_now_():0;
    IOReturn status=has_manifest?vm_->publishManifest(manifest,manifest_count,manifest_complete,manifest_has_cpu_tags):vm_->publishMapped();
    if(timing_on_)last_segs_.publish_manifest=timing_now_()-t_p0;
    /* uke: every IB's own lines reach DRAM before the write pointer moves (Snapintosh cleans each packet to PoC before its doorbell). */
    for(size_t i=0;i<count && !status && ib_publish;++i) {
        const IOReturn published=vm_->publishRange(buffers[i].iova,(size_t)buffers[i].bytes);
        native_uke_ib_publish[0]=native_uke_ib_publish[0]+1;native_uke_ib_publish[1]=native_uke_ib_publish[1]+(uint32_t)buffers[i].bytes;
        if(published)native_uke_ib_publish[2]=(uint32_t)published;
    }
    for(size_t i=0;i<count && i<UkeIbCheck && !status && ib_check;++i) {
        volatile uint32_t *z=native_uke_ib_zero;
        uint32_t after=0;
        if(!ib_read[i] || !vm_->gpuWord(buffers[i].iova,&after)) {z[11]=z[11]+1;continue;}
        z[0]=z[0]+1;
        if(ib_before[i])continue;
        z[1]=z[1]+1;
        if(after) {
            if(!z[2]) {z[4]=vm_->kindAt(buffers[i].iova);z[5]=(uint32_t)proc_selfpid();z[6]=(uint32_t)buffers[i].iova;}
            z[2]=z[2]+1;
        } else {
            if(!z[3]) {z[7]=vm_->kindAt(buffers[i].iova);z[8]=(uint32_t)proc_selfpid();z[9]=(uint32_t)buffers[i].iova;z[10]=(uint32_t)buffers[i].bytes;}
            z[3]=z[3]+1;
        }
    }
    if(!status && sample) {
        (void)vm_->sampleWord(buffers[0].iova,&ignored,&after);
        const uint32_t pre_recover_after=after;
        /* Belt-and-suspenders: if a write-combined user BO still had genuinely dirty CPU lines past submission #16
         * (cachedRead32's DC CIVAC visibly changed DRAM from before to after==cached, ruling out failed reads or stale
         * clean lines), first re-assert WC on that BO and clean for this submission; only distrust the whole VM if
         * re-assertion fails, finds no page attribute drift (already WC yet cached), or repeats past 2 recoveries. */
        const unsigned kind=vm_->kindAt(buffers[0].iova);
        const bool wc_trusted_before=vm_->writeCombinedTrusted();
        const bool coherent_expected_dirty=
            (kind&16u) && !(kind&2u) && cached!=before && pre_recover_after==cached;
        bool wc_recovery_attempted=false;
        bool wc_recoverable=false;
        if(cached!=before && after==cached && (kind&2u) && wc_trusted_before) {
            wc_recovery_attempted=true;
            uint32_t boReset=0;
            bool isSystem=false;
            unsigned int pmapAttr=~0u;
            const IOReturn reassertRc=vm_->reassertWriteCombinedAt(buffers[0].iova,&boReset,&isSystem,&pmapAttr);
            __atomic_fetch_add(&native_adreno_wc_reassert_hits[0],1u,__ATOMIC_RELAXED);
            if(boReset) {
                __atomic_fetch_add(&native_adreno_wc_reassert_hits[1],boReset,__ATOMIC_RELAXED);
                native_adreno_wc_audit[5]=native_adreno_wc_audit[5]+boReset;
            }
            const uint32_t hit=vm_->noteWcDirtyRecovery();
            constexpr uint32_t kMaxWcDirtyRecoveries=3u;
            wc_recoverable=(reassertRc==kIOReturnSuccess && boReset>0u && hit<kMaxWcDirtyRecoveries);
            if(!wc_recoverable) {
                vm_->distrustWriteCombined();
                native_adreno_wc_distrusted=native_adreno_coherence[0]+1;
            }
            status=vm_->publishMapped();
            if(!status)(void)vm_->sampleWord(buffers[0].iova,&ignored,&after);
            static unsigned lateDirtyLogged=0;
            if(lateDirtyLogged<16) {
                ++lateDirtyLogged;
                IOLog("NativeAdrenoSubmit: late dirty WC IB pid=%d asid=%u iova=%#llx kind=%#x sys=%u pmap_attr=%#x reset=%u rc=%#x hit=%u c=%#x u=%#x v=%#x -> %s\n",
                      proc_selfpid(),vm_->asid(),(unsigned long long)buffers[0].iova,kind,isSystem?1u:0u,pmapAttr,
                      boReset,(unsigned)reassertRc,hit,cached,before,after,
                      wc_recoverable?"reassert WC":"distrust WC");
            }
        }
        const bool any_diff=(cached!=before || before!=pre_recover_after || before!=after);
        if(any_diff) {
            const char *action=wc_recovery_attempted?(wc_recoverable?"reassert WC":"distrust WC"):
                coherent_expected_dirty?"coherent-wb-ok":
                (kind&2u)?(wc_trusted_before?"wc-other":"wc-distrusted"):"noncoherent-diff";
            bool isSystem=false;
            unsigned int pmapAttr=~0u;
            (void)vm_->inspectAt(buffers[0].iova,&isSystem,&pmapAttr);
            /* Separate small budgets so expected IO-coherent WB-IS dirty lines never starve genuine mismatch logs. */
            static unsigned coherentDiagLogged=0;
            static unsigned mismatchDiagLogged=0;
            unsigned &counter=coherent_expected_dirty?coherentDiagLogged:mismatchDiagLogged;
            if(counter<4u) {
                ++counter;
                IOLog("NativeAdrenoSubmit: coherence sample pid=%d asid=%u iova=%#llx kind=%#x sys=%u wcTrusted=%u pmap_attr=%#x c=%#x u=%#x v=%#x after=%#x action=%s\n",
                      proc_selfpid(),vm_->asid(),(unsigned long long)buffers[0].iova,kind,
                      isSystem?1u:0u,wc_trusted_before?1u:0u,pmapAttr,
                      cached,before,pre_recover_after,after,action);
            }
        }
        native_adreno_coherence[0]=native_adreno_coherence[0]+1;
        native_adreno_coherence[1]=cached;native_adreno_coherence[2]=before;native_adreno_coherence[3]=after;
        if((cached!=before || before!=after) && !coherent_expected_dirty) {
            if(!native_adreno_coherence[4]) {
                native_adreno_coherence[5]=cached;native_adreno_coherence[6]=before;native_adreno_coherence[7]=after;
            }
            native_adreno_coherence[4]=native_adreno_coherence[4]+1;
        }
    }
    /* No TLB invalidation before a submission: a map fills only invalid leaves (no TLB holds an invalid descriptor), an unmap drops
     * its own pages before it returns, and the tables above the leaves never change. The TLBIALL here emptied the GPU's TLB on every
     * submission (10944 in i568), so each frame began with page walks. A stalled fence still invalidates (below). */
    if(status) {
        for(size_t i=0;i<handle_count;++i) {vm_->retireJobAfterCompletion(handles[i]);++stats_.references_retired;}
        return status;
    }
    /* The ring this job goes to (the first ring alone unless the board turned the switch on). */
    unsigned index=preemption()?ringForPriority():0;
    /* A priority change cannot overtake this queue's earlier submissions. It moves
     * rings once its outstanding prefix has completed. Queue IDs are globally scoped. */
    for(const auto &earlier:jobs_)
        if(earlier.active && earlier.queue==queue) {index=earlier.ring;break;}
    NativeAdrenoRing *const target=ring(index);
    /* Diagnostic only. A system BO without a kernel mapping takes a fresh
     * physical map/unmap for each of these 28 words, under the submit lock.
     * The WC audits, publication and recovery checks above remain independent. */
    if(native_adreno_diag || ib_check) {
        const uint32_t slot=native_adreno_ib_log_count&3;uint32_t head[28];
        (void)vm_->peekWords(buffers[0].iova,head,28);
        native_adreno_ib_log[slot][0]=target->lastSubmitted()+1;native_adreno_ib_log[slot][1]=(uint32_t)buffers[0].iova;
        native_adreno_ib_log[slot][2]=(uint32_t)(buffers[0].iova>>32);native_adreno_ib_log[slot][3]=(uint32_t)buffers[0].bytes;
        for(unsigned i=0;i<28;++i)native_adreno_ib_log[slot][4+i]=head[i];
        native_adreno_ib_log_count=native_adreno_ib_log_count+1;
    }
    target->useContext(ring(0)->context());
    status=useVm(vm,clock,index);
    if(status) {
        for(size_t i=0;i<handle_count;++i) {vm_->retireJobAfterCompletion(handles[i]);++stats_.references_retired;}
        return status;
    }
    /* One numbering for both rings: a fence tells its own ring, and a switch's arrival retires the jobs queued behind it. */
    /* The board's earlier submissions (the CP init and the probes) numbered themselves on the first ring: the next number is above
     * every ring's newest, and above the last this object handed out. */
    uint32_t base=fence_issued_;
    for(unsigned i=0;i<ring_count_;++i)base=fenceNewer(base,ring(i)->lastSubmitted());
    const uint32_t number=NativeAdrenoNextFence(base);
    value=base;
    const uint64_t t_f0=timing_on_?timing_now_():0;
    status=preemption()?target->submitFramed(words,word_count,number,&value):target->submitFramed(words,word_count,&value);
    if(timing_on_)last_segs_.submit_framed=timing_now_()-t_f0;
    if(status) {
        if(!value)fence_issued_=base;
        /* A poisoned ring may already have consumed the WPTR write, so the
         * referenced buffers cannot be retired here. */
        if(target->poisoned()) {
            static constexpr Job kEmptyJob{};
            *job=kEmptyJob;++stats_.poisoned_jobs;
            for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
            job->count=handle_count;job->queue=queue;job->active=true;job->vm_next=vm_->nextHandle();job->vm=vm;
            return poison();
        }
        while(handle_count) {vm_->retireJobAfterCompletion(handles[--handle_count]);++stats_.references_retired;}
        /* No room in the ring yet: the caller waits for an earlier job and submits again. */
        return status==kIOReturnNoResources?kIOReturnBusy:status;
    }
    for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
    job->count=handle_count;job->fence=value;job->queue=queue;job->active=true;job->vm_next=vm_->nextHandle();job->vm=vm;
    job->write_count=0;
    job->writes_complete=has_manifest && manifest_complete && !global_imports_.hasPartialAlias() &&
        vm_->collectWriteTargets(manifest,manifest_count,manifest_complete,job->writes,Job::JobWriteMax,&job->write_count);
    job->context=target->context();job->word_count=word_count;job->ring=uint8_t(index);
    job->priority=int8_t(next_priority_);job->role=uint8_t(next_role_);
    job->loaded=uint8_t(preemption()?preempt_.loaded():0);job->flight=preemption() && preempt_.inFlight()?1:0;
    fence_issued_=value;
    if(preemption())noteFence(value,uint8_t(index));
    publishLocklessState();
    job->submit_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
    if(clock && clock->now_us) {clock_now_=clock->now_us;clock_cookie_=clock->cookie;}
    job->level=&native_gpu_dcvs?native_gpu_dcvs[1]:0;
    job->owner=next_owner_;next_owner_=0;
    gpuTraceEvent(GpuTraceSubmit,job->owner,value,queue,index,job->priority,job->role,job->loaded,job->flight,job->context,job->submit_us,handle_count);
    MUYU_GPU_TRACE(kErhaiTraceGpuSubmit,value,static_cast<uint32_t>(job->owner),static_cast<uint32_t>(queue));
    for(size_t i=0;i<word_count;++i)job->words[i]=words[i];
    ++stats_.submissions;
    if(outstanding()>stats_.peak_jobs)stats_.peak_jobs=outstanding();
    *fence=value;
    driveSwitch(clock);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::observeFence(uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!fence)return kIOReturnBadArgument;
    if(hasRetiringFenceAtOrBefore(fence))return kIOReturnBusy;
    if(preemption() && fence && fence_issued_ && NativeAdrenoFenceAtOrAfter(fence_issued_,fence) && !find(fence))return kIOReturnSuccess;
    driveSwitch(clock);
    NativeAdrenoRing *const r=ringOfFence(fence);
    if(!r)return kIOReturnBadArgument;
    if(r->current() && r->restorePending() && !r->poisoned())(void)r->restoreWptr();
    const NativeAdrenoRingFence result=r->observeFence(fence,clock,timeout_us,nullptr);
    if(result==NativeAdrenoRingFencePoisoned)return poison();
    if(result==NativeAdrenoRingFenceArgument)return kIOReturnBadArgument;
    if(result==NativeAdrenoRingFenceTimeout)return kIOReturnTimeout;
    return kIOReturnSuccess;
}
/* A stage runs once per stalled fence: when the stage before it has run and the fence has been pending long enough. */
static bool stage_due(uint32_t stage,uint32_t before,uint64_t pending,uint64_t after_us)
{
    return stage==before && pending>=after_us;
}
/* The CP snapshot is taken at 50 ms and at 1 s of one stall. */
static uint32_t stall_snapshots;
static bool snapshot_due(uint32_t *taken,uint64_t pending)
{
    const uint32_t want=pending>=1000000?2:pending>=50000?1:0;
    if(want<=*taken)return false;
    *taken=want;return true;
}
void NativeAdrenoSubmit::noteStall(uint32_t observed,const NativeAdrenoRingClock *clock)
{
    const uint32_t next=NativeAdrenoNextFence(observed);   /* the fence the CP is working on (fence 0 is never issued) */
    const uint64_t now=clock && clock->now_us?clock->now_us(clock->cookie):0;
    /* The ring that fence's job ran on; the first ring when the fence is not one of this submit object's. */
    NativeAdrenoRing *const stalled=ringOfFence(next)?ringOfFence(next):ring(0);
    auto log=[&](uint32_t fence,uint32_t event,uint64_t pending,uint32_t before_r,uint32_t before_w) {
        const uint32_t n=native_adreno_stall_log_count;volatile uint64_t *slot=native_adreno_stall_log[n&31];
        const Job *owner=find(fence);
        slot[0]=now;slot[1]=fence;slot[2]=(uint64_t)event|(uint64_t)stall_timeouts<<8;slot[3]=pending;
        slot[4]=(uint64_t)before_r|(uint64_t)before_w<<16|(uint64_t)stalled->readPointer()<<32|(uint64_t)(stalled->writePointer()&0xffff)<<48;
        slot[5]=owner?owner->queue:0;slot[6]=owner?(owner->handles[0]&0xffffffffffffull)|(uint64_t)owner->count<<48:0;slot[7]=n;
        native_adreno_stall_log_count=n+1;
    };
    if(next!=stall_fence) {
        if(stall_timeouts && now) {
            const uint64_t ms=(stall_last_us-stall_began_us)/1000;
            uint32_t bucket=0;while(bucket<7 && ms>=(1ull<<bucket))++bucket;
            native_adreno_fence_pending[bucket]=native_adreno_fence_pending[bucket]+1;
            if(stall_last_us-stall_began_us>=1000)log(stall_fence,0,stall_last_us-stall_began_us,0,0);   /* shorter ends are ordinary jobs */
        }
        stall_began_us=now;stall_snapshots=0;
        /* The CP moved on: what the stall that just ended took to clear. [9] first-stage recoveries, [10] second, [11] third, [12] timeouts of the longest. */
        if(stall_stage && stall_timeouts) {
            native_adreno_unstick[8+stall_stage]=native_adreno_unstick[8+stall_stage]+1;
            if(stall_timeouts>native_adreno_unstick[12])native_adreno_unstick[12]=stall_timeouts;
        }
        stall_fence=next;stall_timeouts=0;stall_stage=0;
    }
    stall_last_us=now;
    const uint64_t pending=now-stall_began_us;
    /* A fence that stops while the CP sits idle with work in the ring (int-317 hung with RBBM idle, RPTR short of WPTR, both threads at the same
     * cache clean) is nearly always a write pointer the CP never took: giving it again after a few waits ends it in a couple of milliseconds
     * (i343: 206 of 213 stalls ended at the second stage, 60 to 85 ms each, most of it the 100 waits before the write). After 10 waits now:
     * i469 stalled 143 times in about 200 s, each a visible hitch. The same value written again changes nothing when the CP is busy. */
    /* After 10 waits the translations are dropped and the write pointer is given again. i494/i495 measured what ends these: a job lasts about
     * 5 ms against 1 ms waits, so most "stalls" are ordinary jobs still running; the write pointer is never dropped (fenced writes saw no
     * drop) and invalidating at map time changed nothing. i553: the handler ran on 6712 of 6911 jobs. It now waits for 50 ms without
     * progress, measured in time (a timed-out wait is one poll, 100 us or less), and so does the snapshot below. */
    /* At 50 ms without fence progress, re-write CP_RB_WPTR once (safe no-op if the CP is busy; wakes a missed doorbell).
     * Never call vm_->invalidateTlb() on the global kernel VM here (a stalled SMMU causes TLBSYNC timeout -> vm_->fail() ->
     * permanent GPU stream fault before 500 ms hangcheck can recover), and never halt GBIF mid-flight without RBBM_SW_RESET_CMD
     * (drainBus() at 200 ms breaks legitimately slow frames and is only valid inside gpuRestart() before RBBM_SW_RESET_CMD). */
    if(now && stage_due(stall_stage,0,pending,50000)) {
        native_adreno_unstick[0]=native_adreno_unstick[0]+1;native_adreno_unstick[1]=stall_fence;stall_stage=1;
        const uint32_t r0=stalled->readPointer(),w0=stalled->writePointer()&0xffff;
        (void)stalled->kick();
        log(stall_fence,1,pending,r0&0xffff,w0);
    }
    ++stall_timeouts;
    if(!now || !snapshot_due(&stall_snapshots,pending))return;
    uint32_t words[NativeAdrenoRingStallWords]={},fault[4]={};
    if(stalled->stallState(words))return;
    log(next,4,pending,words[8]&0xffff,words[9]&0xffff);
    (void)vm_->faultState(fault);
    for(uint32_t i=0;i<4;++i)native_adreno_stall_mem[i]=fault[i];
    uint64_t ib=0;uint32_t size=0;
    /* The IBs are the stalled job's: read them through its address space (the kernel's maps none of a client's BOs). */
    const Job *job=find(next);
    const NativeAdrenoVm *space=job && job->vm?job->vm:vm_;
    if(!stalled->ibBefore(words[8],&ib,&size))peekIb(space,ib,size,words[12],&native_adreno_stall_mem[4]);
    else peekFetch(space,(uint64_t)words[11]<<32|words[10],&native_adreno_stall_mem[4]);
    if(!stalled->ibBefore(words[16],&ib,&size))peekIb(space,ib,size,words[18],&native_adreno_stall_mem[4+17]);
    else peekFetch(space,(uint64_t)words[11]<<32|words[17],&native_adreno_stall_mem[4+17]);   /* BV IB1 base: the low word only */
    peekFetch(space,(uint64_t)words[21]<<32|words[20],&native_adreno_stall_mem[4+34]);
    {
        uint64_t brIb=(uint64_t)words[11]<<32|words[10],bvIb=(uint64_t)words[11]<<32|words[17];
        if(!stalled->ibBefore(words[8],&ib,&size))brIb=ib;
        if(!stalled->ibBefore(words[16],&ib,&size))bvIb=ib;
        native_adreno_stall_mem[55]=job?(uint32_t)job->vm_next:0;
        native_adreno_stall_mem[56]=(uint32_t)space->handleAt(brIb);
        native_adreno_stall_mem[57]=(uint32_t)space->handleAt(bvIb);
        native_adreno_stall_mem[58]=(uint32_t)space->handleAt((uint64_t)words[21]<<32|words[20]);
    }
    {
        volatile uint32_t *s=native_adreno_stall_job;
        for(unsigned i=0;i<24;++i)s[i]=0;
        s[0]=next;
        if(job) {
            s[1]=(uint32_t)job->owner;s[2]=job->ring;s[3]=job->context;s[4]=(uint32_t)job->count;
            s[5]=job->vm?job->vm->asid():0;s[6]=job->vm && job->vm==table_vm_;
            s[7]=job->submit_us && now>job->submit_us?(uint32_t)((now-job->submit_us)/1000):0;
        }
        const uint64_t fetch[2]={(uint64_t)words[11]<<32|words[10],(uint64_t)words[14]<<32|words[13]};
        for(unsigned f=0;f<2;++f) {
            uint64_t d=0;unsigned level=0xff;
            const uint64_t pa=space->walkDiag(fetch[f],&d,&level);
            volatile uint32_t *o=&s[8+7*f];
            o[0]=(uint32_t)fetch[f];o[1]=(uint32_t)(fetch[f]>>32);o[2]=(uint32_t)d;o[3]=(uint32_t)(d>>32);o[4]=level;
            o[5]=(uint32_t)pa;o[6]=(uint32_t)(pa>>32);
        }
        const uint64_t table=stalled->table();
        s[22]=(uint32_t)table;s[23]=(uint32_t)(table>>48);
        peekFetch(space,fetch[1],native_adreno_stall_ib2);
        uint32_t ringWords[48]={},sqe[4]={};
        const uint32_t first=(words[8]-32)&0xffffu;
        stalled->peekRing(first,ringWords,48);
        native_adreno_stall_ring[0]=first;
        for(unsigned i=0;i<48;++i)native_adreno_stall_ring[1+i]=ringWords[i];
        if(!stalled->sqeState(sqe))for(unsigned i=0;i<4;++i)native_adreno_stall_sqe[i]=sqe[i];
        uint64_t ib1=0;uint32_t ib1Size=0;
        native_adreno_stall_gpuview[0]=0xffffffffu;
        if(!stalled->ibBefore(words[8],&ib1,&ib1Size)) {
            const uint32_t at=native_adreno_stall_mem[4];   /* the window peekIb read */
            native_adreno_stall_gpuview[0]=at;
            for(unsigned i=0;i<16;++i) {
                uint64_t d=0;unsigned level=0;uint32_t value=0xdeadbeefu;
                const uint64_t pa=space->walkDiag(ib1+4ull*(at+i),&d,&level);
                if(pa)value=native_adreno_dram_read32 && !native_adreno_dram_read32(pa,&value)?value:0xdeadbee1u;
                native_adreno_stall_gpuview[1+i]=value;
            }
        }
    }
    for(uint32_t i=0;i<NativeAdrenoRingStallWords;++i)native_adreno_stall[2+i]=words[i];
    native_adreno_stall[1]=stall_timeouts;
    native_adreno_stall[0]=next;
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(hasRetiringFenceAtOrBefore(fence))return kIOReturnBusy;
    Job *job=find(fence);
    if(preemption() && fence && fence_issued_ && NativeAdrenoFenceAtOrAfter(fence_issued_,fence) && !job)return kIOReturnSuccess;
    driveSwitch(clock);
    uint32_t observed=0;
    native_adreno_fence_wait[0]=native_adreno_fence_wait[0]+1;native_adreno_unstick[13]=timeout_us;
    NativeAdrenoRing *const r=job?ring(job->ring):ringOfFence(fence);
    if(!r)return kIOReturnBadArgument;
    if(r->current() && r->restorePending() && !r->poisoned())(void)r->restoreWptr();
    if(!job) {
        native_adreno_fence_wait[6]=native_adreno_fence_wait[6]+1;
        const NativeAdrenoRingFence passed=r->observeFence(fence,clock,timeout_us,&observed);
        if(passed==NativeAdrenoRingFencePoisoned)return poison();
        if(passed==NativeAdrenoRingFenceArgument) {native_adreno_fence_wait[7]=fence;return kIOReturnBadArgument;}
        if(passed==NativeAdrenoRingFenceTimeout) {
            ++stats_.timeouts;
            native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;
            native_adreno_fence_wait[4]=r->lastSubmitted();native_adreno_fence_wait[5]=r->completedFence();
            noteStall(observed,clock);
            return kIOReturnTimeout;
        }
        return kIOReturnSuccess;
    }
    const NativeAdrenoRingFence result=r->wait(fence,clock,timeout_us,&observed);
    if(result==NativeAdrenoRingFencePoisoned)return poison();
    if(result==NativeAdrenoRingFenceArgument) {native_adreno_fence_wait[7]=fence;return kIOReturnBadArgument;}
    if(result==NativeAdrenoRingFenceTimeout) {
        ++stats_.timeouts;
        native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;
        native_adreno_fence_wait[4]=r->lastSubmitted();native_adreno_fence_wait[5]=r->completedFence();
        noteStall(observed,clock);
        return kIOReturnTimeout;
    }
    const uint8_t prev_retire_source=retire_source_;
    retire_source_=RetireSourceWait;
    IOReturn status=release(*job);
    retire_source_=prev_retire_source;
    if(status)return status;
    ++stats_.completed;
    if(preemption() && preempt_.hasOob())driveSwitch(clock);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::waitAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    while(outstanding()) {
        Job *oldest=nullptr;
        for(auto &job:jobs_)if(job.active && (!oldest || NativeAdrenoFenceAfter(oldest->fence,job.fence)))oldest=&job;
        const IOReturn status=wait(oldest->fence,clock,timeout_us);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::waitRange(uint64_t first,uint64_t count,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    while(rangeOutstanding(first,count)) {
        Job *oldest=nullptr;
        for(auto &job:jobs_)if(job.active && job.queue-first<count && (!oldest || NativeAdrenoFenceAfter(oldest->fence,job.fence)))oldest=&job;
        const IOReturn status=wait(oldest->fence,clock,timeout_us);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::hasRetiringFenceAtOrBefore(uint32_t fence) const
{
    if(!fence)return false;
    for(const auto &job:jobs_)if(job.active && job.retiring && NativeAdrenoFenceAtOrAfter(fence,job.fence))return true;
    return false;
}
bool NativeAdrenoSubmit::hasAnyRetiring() const
{
    for(const auto &job:jobs_)if(job.active && job.retiring)return true;
    return false;
}
IOReturn NativeAdrenoSubmit::retireCompleted(bool skip_acquire_jobs)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    /* Coalesce consecutive completed fallback-mode jobs of the same VM into a single acquireImported() pass. */
    Job *fallback[8]{};
    size_t fallback_count=0;
    NativeAdrenoVm *fallback_owner=nullptr;
    auto flushFallback=[&]() -> IOReturn {
        if(!fallback_count)return kIOReturnSuccess;
        NativeAdrenoVm *const fvm=fallback_owner;
        if(fvm) {
            if(fvm->acquireImported()) {
                if(fvm==vm_ || !fvm->poisoned()) {
                    fallback_count=0;fallback_owner=nullptr;
                    return poison();
                }
            }
        }
        for(size_t i=0;i<fallback_count;++i) {
            const IOReturn status=release(*fallback[i],false);
            if(status) {fallback_count=0;fallback_owner=nullptr;return status;}
            ++stats_.completed;
        }
        fallback_count=0;fallback_owner=nullptr;
        return kIOReturnSuccess;
    };
    bool ring_blocked[2]={false,false};
    for(const auto &job:jobs_)if(job.active && job.retiring)ring_blocked[job.ring<2?job.ring:0]=true;
    for(;;) {
        Job *oldest=nullptr;
        bool any_poisoned=false;
        for(auto &job:jobs_) {
            if(!job.active || job.retiring)continue;
            NativeAdrenoRing *const r=ringOfFence(job.fence);
            const NativeAdrenoRingFence state=r?r->observeFence(job.fence,nullptr,0,nullptr):NativeAdrenoRingFenceArgument;
            if(state==NativeAdrenoRingFencePoisoned) {any_poisoned=true;break;}
            if(state!=NativeAdrenoRingFenceComplete)continue;
            const uint8_t rg=job.ring<2?job.ring:0;
            if(ring_blocked[rg])continue;
            bool already_queued=false;
            for(size_t i=0;i<fallback_count;++i)if(fallback[i]==&job) {already_queued=true;break;}
            if(already_queued)continue;
            if(!oldest || NativeAdrenoFenceAfter(oldest->fence,job.fence))oldest=&job;
        }
        if(any_poisoned) {
            (void)flushFallback();
            return poison();
        }
        if(!oldest)break;
        Job &job=*oldest;
        const uint8_t rg=job.ring<2?job.ring:0;
        NativeAdrenoVm *vm=job.vm?job.vm:vm_;
        if(skip_acquire_jobs && (vm==vm_ || !vm->poisoned()) && vm->needsAcquireWork()) {
            ring_blocked[rg]=true;
            continue;
        }
        const bool is_fallback=(vm==vm_ || !vm->poisoned()) && vm->needsAcquireWork();
        if(is_fallback) {
            if(fallback_count && (vm!=fallback_owner || fallback_count==sizeof(fallback)/sizeof(fallback[0]))) {
                const IOReturn fst=flushFallback();
                if(fst)return fst;
            }
            fallback_owner=vm;
            fallback[fallback_count++]=&job;
            continue;
        }
        const IOReturn fst=flushFallback();
        if(fst)return fst;
        const IOReturn status=release(job,false);
        if(status)return status;
        ++stats_.completed;
    }
    const IOReturn fst=flushFallback();
    if(fst)return fst;
    /* Flush any off-lock-deferred WPTR on the currently active ring before returning. */
    for(unsigned i=0;i<ring_count_;++i) {
        NativeAdrenoRing *const r=ring(i);
        if(r && r->current() && r->restorePending() && !r->poisoned())(void)r->restoreWptr();
    }
    /* A ring that went idle leaves the CP to the other ring's queued work (driveSwitch decides by priority). */
    driveSwitch(nullptr);
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::abortRetireBatch(RetireBatch &batch)
{
    for(size_t i=0;i<batch.acquire_count;++i) {
        const auto &it=batch.acquires[i];
        if(it.vm)it.vm->unpinAcquireItem(it.vm_handle);
    }
    for(size_t i=0;i<batch.job_count;++i)if(batch.jobs[i])batch.jobs[i]->retiring=false;
    batch.job_count=0;batch.acquire_count=0;batch.more=false;
}
IOReturn NativeAdrenoSubmit::beginRetireCompleted(RetireBatch *batch)
{
    if(!batch)return kIOReturnBadArgument;
    *batch={};
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    bool ring_blocked[2]={false,false};
    for(const auto &job:jobs_)if(job.active && job.retiring)ring_blocked[job.ring<2?job.ring:0]=true;
    bool visited_blocked=false;
    for(;;) {
        Job *oldest=nullptr;
        bool any_poisoned=false;
        for(auto &job:jobs_) {
            if(!job.active || job.retiring)continue;
            NativeAdrenoRing *const r=ringOfFence(job.fence);
            const NativeAdrenoRingFence state=r?r->observeFence(job.fence,nullptr,0,nullptr):NativeAdrenoRingFenceArgument;
            if(state==NativeAdrenoRingFencePoisoned) {any_poisoned=true;break;}
            if(state!=NativeAdrenoRingFenceComplete)continue;
            const uint8_t rg=job.ring<2?job.ring:0;
            if(ring_blocked[rg]) {visited_blocked=true;continue;}
            if(!oldest || NativeAdrenoFenceAfter(oldest->fence,job.fence))oldest=&job;
        }
        if(any_poisoned) {
            abortRetireBatch(*batch);
            return poison();
        }
        if(!oldest)break;
        Job &job=*oldest;
        const uint8_t rg=job.ring<2?job.ring:0;
        NativeAdrenoVm *vm=job.vm?job.vm:vm_;
        if(vm!=vm_ && vm->poisoned()) {
            const IOReturn status=release(job,false);
            if(status) {abortRetireBatch(*batch);return status;}
            ++stats_.completed;
            ++batch->inline_retired;
            continue;
        }
        if(batch->job_count>=RetireBatchMaxJobs) {batch->more=true;break;}
        const NativeAdrenoVm::AcquireCollect col=
            vm->collectAcquireFallback(job.vm_next,batch->acquires,RetireBatchMaxAcquires,&batch->acquire_count);
        if(col==NativeAdrenoVm::AcquireCollect::DoneInline) {
            const IOReturn status=release(job,false);
            if(status) {abortRetireBatch(*batch);return status;}
            ++stats_.completed;
            ++batch->inline_retired;
        } else if(col==NativeAdrenoVm::AcquireCollect::Collected) {
            job.retiring=true;
            ring_blocked[rg]=true; /* No later job on this ring may retire ahead of this retiring job */
            batch->jobs[batch->job_count++]=&job;
        } else if(col==NativeAdrenoVm::AcquireCollect::Overflow) {
            if(batch->job_count>0) {batch->more=true;break;}
            /* Single job exceeds batch acquire capacity: retire synchronously inline. */
            const IOReturn status=release(job,true);
            if(status) {abortRetireBatch(*batch);return status;}
            ++stats_.completed;
            ++batch->inline_retired;
        } else {
            abortRetireBatch(*batch);
            return poison(PoisonAcquireCollect);
        }
    }
    if(visited_blocked && batch->job_count>0)batch->more=true;
    for(unsigned i=0;i<ring_count_;++i) {
        NativeAdrenoRing *const r=ring(i);
        if(r && r->current() && r->restorePending() && !r->poisoned())(void)r->restoreWptr();
    }
    driveSwitch(nullptr);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::finishRetireCompleted(const RetireBatch &batch)
{
    bool global_err=false;
    NativeAdrenoVm *failed_client_vms[RetireBatchMaxAcquires]{};
    size_t failed_client_vm_count=0;
    auto isFailedClientVm=[&](const NativeAdrenoVm *v) {
        for(size_t k=0;k<failed_client_vm_count;++k)if(failed_client_vms[k]==v)return true;
        return false;
    };
    /* Always unpin every mapping first, even if an error or poison occurred while unlocked. */
    for(size_t i=0;i<batch.acquire_count;++i) {
        const auto &it=batch.acquires[i];
        if(it.vm && it.vm->finishAcquireItem(it.vm_handle,it.gpu_write_dec,it.status)!=kIOReturnSuccess) {
            if(it.vm==vm_) {
                global_err=true;
            } else {
                /* Isolate non-kernel client VM failure to that VM rather than global poison(). */
                it.vm->noteHang(true);
                if(!isFailedClientVm(it.vm) && failed_client_vm_count<RetireBatchMaxAcquires)
                    failed_client_vms[failed_client_vm_count++]=it.vm;
            }
        }
    }
    IOReturn result=kIOReturnSuccess;
    for(size_t i=0;i<batch.job_count;++i) {
        Job *job=batch.jobs[i];
        if(!job)continue;
        job->retiring=false;
        if(!global_err && !poisoned_) {
            const bool client_failed=job->vm && job->vm!=vm_ && isFailedClientVm(job->vm);
            const IOReturn st=release(*job,!client_failed);
            if(st) {
                if(job->vm && job->vm!=vm_) {
                    job->vm->noteHang(true);
                    if(!result)result=st;
                } else {
                    global_err=true;
                    result=st;
                }
            } else {
                ++stats_.completed;
                poison_recover_attempts_=0;
                if(client_failed && !result)result=kIOReturnIOError;
            }
        }
    }
    if(global_err && !poisoned_)result=poison(PoisonFinishRetire);
    else if(poisoned_ && !result)result=kIOReturnNotReady;
    if(!poisoned_)driveSwitch(nullptr);
    return result;
}
bool NativeAdrenoSubmit::madeProgress(NativeAdrenoRing *target)
{
    if(progress_retries_>=3)return false;
    uint32_t state[6]={},bv[5]={};
    const unsigned slot=target==ring(0)?0u:1u;
    uint32_t *previous=last_cp_[slot];
    uint32_t *previous_bv=last_bv_[slot];
    if(target->progressState(state) || target->bvProgressState(bv))return false;
    bool progress=false;
    for(unsigned i=0;i<6;++i)if(state[i]!=previous[i])progress=true;
    for(unsigned i=0;i<5;++i)if(bv[i]!=previous_bv[i])progress=true;   /* BR may be waiting for a visibility pass BV still runs */
    for(unsigned i=0;i<6;++i)previous[i]=state[i];
    for(unsigned i=0;i<5;++i)previous_bv[i]=bv[i];
    if(!progress)return false;
    ++progress_retries_;
    return true;
}
IOReturn NativeAdrenoSubmit::hangCheck(bool *hung)
{
    if(!hung)return kIOReturnBadArgument;*hung=false;
    if(!attached_)return kIOReturnNotReady;
    if(poisoned_) {
        if(poison_recover_attempts_<kMaxPoisonRecoverAttempts) {
            ++poison_recover_attempts_;
            ++stats_.hangs;
            *hung=true;
            return kIOReturnSuccess;
        }
        return kIOReturnNotReady;
    }
    /* The newest submission of either ring: each ring's fence numbers rise, so the later of the two is the device's newest. */
    const uint32_t last0=ring(0)->lastSubmitted(),last1=preemption()?ring(1)->lastSubmitted():0;
    const uint32_t last=fenceNewer(last0,last1);
    if(!last && !preempt_.inFlight())return kIOReturnSuccess;
    /* A job on either non-loaded ring that the CP cannot reach (preempt_dead_, or stranded while the loaded ring is idle). */
    if(preemption()) {
        if(preemptNudgeEnabled() && preempt_.inFlight() && !preempt_dead_) {
            const uint32_t before_nudges=preempt_nudges_;
            driveSwitch(nullptr);
            if(preempt_nudges_!=before_nudges)return kIOReturnSuccess;
        }
        const uint64_t now=clock_now_?clock_now_(clock_cookie_):0;
        const uint32_t loaded=preempt_.loaded();
        const bool reachable=!preempt_.inFlight() && !pendingOn(loaded);
        const Job *stranded=nullptr;
        for(const auto &job:jobs_)if(job.active && !job.retiring && job.ring!=loaded) {
            const bool aged=reachable && now && job.submit_us && now-job.submit_us>PreemptStrandedUs;
            if(preempt_dead_ || aged) {stranded=&job;break;}
        }
        /* An idle return can time out after the last job retired. Only a CP restart
         * can disarm a dead switch and make it safe to tear down the VM. */
        if(stranded || (preempt_dead_ && preempt_.inFlight())) {
            if(!preempt_dead_)markPreemptDead(3);
            stranded_=true;*hung=true;++stats_.hangs;
            return kIOReturnSuccess;
        }
    }
    if(!last)return kIOReturnSuccess;
    /* Observe the oldest unretired active job across all rings so completion on one ring cannot hide a stall on the other. */
    uint32_t targetFence=last;
    NativeAdrenoRing *r=ringOfFence(last)?ringOfFence(last):ring(0);
    bool haveUnretired=false;
    for(const auto &job:jobs_) {
        if(!job.active || job.retiring)continue;
        NativeAdrenoRing *const jr=ringOfFence(job.fence)?ringOfFence(job.fence):ring(0);
        uint32_t jdone=0;
        const NativeAdrenoRingFence jst=jr->observeFence(job.fence,nullptr,0,&jdone);
        if(jst==NativeAdrenoRingFencePoisoned)return poison(PoisonRingFence);
        if(jst!=NativeAdrenoRingFenceComplete && (!haveUnretired || NativeAdrenoFenceAfter(targetFence,job.fence))) {
            targetFence=job.fence;r=jr;haveUnretired=true;
        }
    }
    uint32_t fence=0;
    if(r->observeFence(targetFence,nullptr,0,&fence)==NativeAdrenoRingFencePoisoned)return poison(PoisonRingFence);
    if(fence!=hang_fence_) {hang_fence_=fence;progress_retries_=0;return kIOReturnSuccess;}
    if(fence && NativeAdrenoFenceAtOrAfter(fence,targetFence))return kIOReturnSuccess;
    if(madeProgress(r))return kIOReturnSuccess;
    progress_retries_=0;++stats_.hangs;*hung=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::recover(NativeAdrenoRestart restart,void *cookie,const NativeAdrenoRingClock *clock,
    NativeAdrenoRecovery *out)
{
    if(!out)return kIOReturnBadArgument;*out={};
    native_adreno_recover_trace[0]=0;native_adreno_recover_trace[1]=0;
    if(!attached_)return kIOReturnNotReady;
    if(!restart)return kIOReturnUnsupported;
    /* The newest fence of either ring and what the CP last wrote on the ring the restart left it on (the first ring). */
    const uint32_t last0=ring(0)->lastSubmitted(),last1=preemption()?ring(1)->lastSubmitted():0;
    const uint32_t last=fenceNewer(last0,last1);
    uint32_t fence=0;
    const bool stranded=stranded_;
    stranded_=false;last_stranded_=stranded;
    if(stranded) {
        /* No job is to blame: the second ring's work never got a CP. What each ring finished retires by that ring's own fence, and the
         * replay starts below the oldest job left, whichever ring it sat on. */
        uint32_t maxDone=fenceNewer(last_retired_fence_[0],last_retired_fence_[1]);
        for(auto &job:jobs_)if(job.active) {
            uint32_t done=0;
            NativeAdrenoRing *const r=ringOfFence(job.fence)?ringOfFence(job.fence):ring(0);
            if(!r->fenceValue(&done) && done) {
                maxDone=fenceNewer(maxDone,done);
                if(NativeAdrenoFenceAtOrAfter(done,job.fence)) {
                    IOReturn status=release(job);if(status)return status;
                    ++stats_.completed;
                }
            }
        }
        bool any=false;uint32_t oldest=last;
        for(auto &job:jobs_)if(job.active && (!any || NativeAdrenoFenceAfter(oldest,job.fence))) {oldest=job.fence;any=true;}
        fence=any?fencePredecessor(oldest,maxDone):last;
        ++rescues_;
        native_adreno_recover_trace[2]=fence;native_adreno_recover_trace[3]=last;
    } else if(preemption()) {
        /* Two rings: a job is done when its own ring's fence says so (ring 0's fence alone knows nothing of what ring 1 finished, and
         * would name a finished job as the hung one). The oldest job left is the one the CP was running, the others wait behind it. */
        bool any=false;uint32_t oldest=last;
        uint32_t maxDone=fenceNewer(last_retired_fence_[0],last_retired_fence_[1]);
        for(auto &job:jobs_)if(job.active) {
            uint32_t done=0;
            NativeAdrenoRing *const r=ringOfFence(job.fence)?ringOfFence(job.fence):ring(0);
            if(!r->fenceValue(&done) && done)maxDone=fenceNewer(maxDone,done);
            if(done && NativeAdrenoFenceAtOrAfter(done,job.fence)) {
                IOReturn status=release(job);if(status)return status;
                ++stats_.completed;
            } else if(!any || NativeAdrenoFenceAfter(oldest,job.fence)) {oldest=job.fence;any=true;}
        }
        fence=any?fencePredecessor(oldest,maxDone):last;
        native_adreno_recover_trace[2]=fence;native_adreno_recover_trace[3]=last;
    } else {
        const IOReturn fr=ring(0)->fenceValue(&fence);
        native_adreno_recover_trace[2]=fence;native_adreno_recover_trace[3]=last;
        if(fr || (fence && (!last || NativeAdrenoFenceAfter(fence,last)))) {
            if(!poisoned_) {
                native_adreno_recover_trace[0]=1;native_adreno_recover_trace[1]=uint32_t(fr);
                return poison(PoisonRecover);
            }
            fence=last_retired_fence_[0];
            if(fence && (!last || NativeAdrenoFenceAfter(fence,last)))fence=last;
        }
        /* What already completed retires as usual (wrap-safe 32-bit comparison). */
        for(auto &job:jobs_)if(job.active && fence && NativeAdrenoFenceAtOrAfter(fence,job.fence)) {
            IOReturn status=release(job);if(status)return status;
            ++stats_.completed;
        }
    }
    const bool behind=(!fence && last!=0) || (fence && last && NativeAdrenoFenceAfter(last,fence));
    /* When stranded (preemption rescue, no guilty job), restart below the oldest uncompleted job so the replay loop
     * replays oldest..last instead of skipping oldest and leaking its job slot. */
    const uint32_t hung=(!stranded && behind)?NativeAdrenoNextFence(fence):fence;
    Job *guilty=(!stranded && behind)?find(hung):nullptr;
    out->fence=hung;
    /* uke: the guilty process's queued jobs are not replayed (their command streams hit the same trap: log M30 restarted the GPU once a
     * second for 7 s, replaying 5, 5, 4, 3, 2, 1 of iconservicesagent's jobs); like msm, only other contexts' work runs again. */
    NativeAdrenoVm *guilty_vm=nullptr;
    if(guilty) {
        NativeAdrenoVm *vm=guilty->vm?guilty->vm:vm_;
        const uint64_t now=(clock && clock->now_us)?clock->now_us(clock->cookie):0;
        vm->noteHang(vm!=vm_,now);out->guilty=vm;
        if(vm!=vm_)guilty_vm=vm;
    }
    /* A hang inside a second-ring job is blamed on the second ring: it is given up (reason 4), the replay and everything after run on the first. */
    if(guilty && guilty->ring==1)markPreemptDead(4);
    recovery_info_[0]=guilty?uint32_t(guilty->ring):9;recovery_info_[1]=last0;recovery_info_[2]=last1;recovery_info_[3]=preemption()?preempt_.loaded():0;
    struct RecoveringGuard {
        NativeAdrenoSubmit *self;
        explicit RecoveringGuard(NativeAdrenoSubmit *s,uint32_t frozen_issued,uint32_t frozen_retired):self(s) {
            self->recovering_=true;
            self->recover_frozen_issued_=frozen_issued;
            self->recover_frozen_retired_=frozen_retired;
            self->publishLocklessState();
        }
        ~RecoveringGuard() {
            self->recovering_=false;
            self->publishLocklessState();
        }
    } recoveringGuard(this,last,fence);
    IOReturn status=restart(cookie,ring(0),hung);
    out->status=status;
    if(status) {native_adreno_recover_trace[0]=2;native_adreno_recover_trace[1]=uint32_t(status);return poison(PoisonRecover);}
    poisoned_=false;poison_reason_=PoisonNone;poison_recover_attempts_=0;hang_fence_=hung;progress_retries_=0;
    if(guilty) {status=release(*guilty);if(status)return status;}
    /* The GPU is idle after the restart's CP init: the CPU installs the kernel table, and each replayed job switches to its own. */
    if(table_mode_) {
        if(!write_table_) {native_adreno_recover_trace[0]=3;native_adreno_recover_trace[1]=0;return poison();}
        status=write_table_(table_cookie_,vm_->ttbr0());
        if(status) {native_adreno_recover_trace[0]=3;native_adreno_recover_trace[1]=uint32_t(status);return poison();}
        if(table_mode_==2)ring(0)->tableInstalled(vm_->ttbr0());
        table_vm_=vm_;
    }
    /* The restart's CP init ran on the first ring: it is the one the CP runs and every replayed job goes there, whatever ring it
     * came from (the words are ring-agnostic and their fence numbers are kept, so each waiter still finds its value). */
    if(preemption()) {
        preempt_.restart(0);low_service_us_=low_slice_until_=0;aging_grant_=false;preempt_nudges_=0;
        ring(0)->setCurrent(true);
        if(ring(1)->restartSecondary(hung))return poison();
        ring(1)->setCurrent(false);
        const uint64_t ttbr0=vm_->ttbr0();
        for(unsigned i=0;i<ring_count_;++i) {
            ring(i)->tableInstalled(ttbr0);
            if(ring(i)->resetExecutedTable(ttbr0))return poison();
            if(preempt_setup_.pages.record_cpu[i] &&
               ring(i)->writePreemptRecord(preempt_setup_.pages.record_cpu[i]))return poison();
            if(preempt_setup_.pages.smmu_cpu[i] &&
               !NativeAdrenoPreempt::writeSmmuInfo(preempt_setup_.pages.smmu_cpu[i],ttbr0,uint32_t(ttbr0>>48),0))
                return poison();
        }
    }
    last_retire_us_[0]=last_retire_us_[1]=0;
    uint32_t nop=0;
    if(AdrenoPM4Type7(0x10,0,&nop)!=AdrenoPM4Success) {native_adreno_recover_trace[0]=4;return poison();}   /* CP_NOP */
    for(uint32_t next=NativeAdrenoNextFence(hung);last && NativeAdrenoFenceAtOrAfter(last,next);next=NativeAdrenoNextFence(next)) {
        Job *job=find(next);
        NativeAdrenoVm *vm=job && job->vm?job->vm:vm_;
        const bool skipped=job && guilty_vm && vm==guilty_vm;
        if(skipped)native_uke_replay_skipped=native_uke_replay_skipped+1;
        const bool run=job && !vm->unusable() && !vm->poisoned() && job->word_count && !skipped;
        NativeAdrenoVm *const targetVm=run?vm:vm_;
        if(table_mode_==1 && targetVm!=table_vm_) {
            /* All replay runs on ring 0. The job list still holds fences not yet reissued,
             * so prove the hardware ring idle before writing the client's TTBR0. */
            status=ring(0)->idle(clock,2000000);
            if(!status)status=write_table_(table_cookie_,targetVm->ttbr0());
            if(!status) {
                table_vm_=targetVm;
                native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;
            }
        } else {
            status=useVm(targetVm,clock);
        }
        if(status) {native_adreno_recover_trace[0]=5;native_adreno_recover_trace[1]=uint32_t(status);return poison();}
        ring(0)->useContext(job?job->context:0);
        uint32_t value=0;
        // A rescued secondary ring can fill the primary. Drain a submitted
        // prefix once before retrying. Never replay onto a dead secondary.
        auto replay=[&]() {return preemption()?ring(0)->submitFramed(run?job->words:&nop,run?job->word_count:1,next,&value):
            ring(0)->submitFramed(run?job->words:&nop,run?job->word_count:1,&value);};
        status=replay();
        for(unsigned drainTry=0;
            status==kIOReturnNoResources && out->replayed && drainTry<8u;
            ++drainTry) {
            uint32_t observed=0;
            const uint32_t waitTarget=ring(0)->lastSubmitted();
            const NativeAdrenoRingFence dr=ring(0)->observeFence(waitTarget,clock,250000,&observed);
            if(dr!=NativeAdrenoRingFenceComplete && dr!=NativeAdrenoRingFenceTimeout)break;
            status=replay();
            if(dr==NativeAdrenoRingFenceTimeout && status==kIOReturnNoResources && (!clock || !clock->now_us))break;
        }
        if(status || value!=next) {native_adreno_recover_trace[0]=6;native_adreno_recover_trace[1]=status?uint32_t(status):value;return poison(PoisonRecover);}
        if(job) {
            if(job->replays<255)++job->replays;
            job->replay_us=clock && clock->now_us?clock->now_us(clock->cookie):0;
        }
        if(job && preemption()) {job->ring=0;noteFence(next,0);}
        ++out->replayed;
    }
    ++stats_.restarts;
    __atomic_fetch_add(&recovery_epoch_,1u,__ATOMIC_RELEASE);
    fence_issued_=last;
    return kIOReturnSuccess;
}

uint32_t NativeAdrenoSubmit::lastIssuedFence() const {
    uint32_t last=fence_issued_;
    for(unsigned i=0;i<ring_count_;++i) {
        NativeAdrenoRing *const r=rings_[i];
        if(r)last=fenceNewer(last,r->lastSubmitted());
    }
    return last;
}

IOReturn NativeAdrenoSubmit::resetAfterColdRestart(uint32_t completed) {
    if(!attached_ || !vm_ || !ring(0))return kIOReturnNotReady;
    const uint64_t ttbr0=vm_->ttbr0();
    if(table_mode_) {
        if(!write_table_)return poison(PoisonColdRestart);
        const IOReturn st=write_table_(table_cookie_,ttbr0);
        if(st)return poison(PoisonColdRestart);
        if(table_mode_==2)ring(0)->tableInstalled(ttbr0);
        table_vm_=vm_;
    }
    if(preemption()) {
        preempt_.restart(0);
        preempt_dead_=false;
        dead_reason_=0;
        stranded_=false;
        low_service_us_=low_slice_until_=0;
        aging_grant_=false;
        preempt_nudges_=0;
        ring(0)->setCurrent(true);
        ring(0)->clearRestoreWptr();
        if(ring(1)) {
            const IOReturn r1=ring(1)->restartSecondary(completed);
            if(r1)return poison(PoisonColdRestart);
            ring(1)->setCurrent(false);
            ring(1)->clearRestoreWptr();
        }
        /* Rewrite DDR preemption records and SMMU info pages after resetting both rings so post-s2idle
         * 0 -> 1 preemption never resumes Ring 1 at a stale pre-suspend rptr inside zeroed ring memory. */
        for(unsigned i=0;i<ring_count_;++i) {
            if(!ring(i))continue;
            ring(i)->tableInstalled(ttbr0);
            if(ring(i)->resetExecutedTable(ttbr0))return poison(PoisonColdRestart);
            if(preempt_setup_.pages.record_cpu[i] &&
               ring(i)->writePreemptRecord(preempt_setup_.pages.record_cpu[i]))
                return poison(PoisonColdRestart);
            if(preempt_setup_.pages.smmu_cpu[i] &&
               !NativeAdrenoPreempt::writeSmmuInfo(preempt_setup_.pages.smmu_cpu[i],ttbr0,uint32_t(ttbr0>>48),0))
                return poison(PoisonColdRestart);
        }
    }
    last_retire_us_[0]=last_retire_us_[1]=0;
    poisoned_=false;
    poison_reason_=PoisonNone;
    poison_recover_attempts_=0;
    hang_fence_=completed;
    progress_retries_=0;
    __atomic_fetch_add(&recovery_epoch_,1u,__ATOMIC_RELEASE);
    publishLocklessState();
    return kIOReturnSuccess;
}

void NativeAdrenoSubmit::markPreemptDead(uint32_t reason) {
    (void)preempt_.releaseKeepalive();
    preempt_.releaseOob();
    if(!preempt_dead_) {
        preempt_dead_=true;
        dead_reason_=reason;
        __atomic_fetch_add(&recovery_epoch_,1u,__ATOMIC_RELEASE);
    }
}
