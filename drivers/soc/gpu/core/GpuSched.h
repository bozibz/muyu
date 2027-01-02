/* SPDX-License-Identifier: MIT */
#ifndef GPU_SCHED_H
#define GPU_SCHED_H
#include <stddef.h>
#include <stdint.h>
#include <IOKit/IOTypes.h>

/* XNU scheduling services used by drivers/soc/gpu/core/ behind one small contract
 * so ASan/UBSan host tests can run the exact same core code on host threads. */
enum : int {A830WaitWaiting=-1,A830WaitAwakened=0,A830WaitTimedOut=1,A830WaitInterrupted=2,A830WaitRestart=3};
typedef void (*A830CallFn)(void *param0,void *param1);

/* Shared PM4 / fence timing constants used by core/GpuScheduler and core/GpuDevice. */
enum : uint32_t {
    GPU_PM4_CP_INDIRECT_BUFFER     = 0x3fu,
    GPU_PM4_CP_NOP                 = 0x10u,
    GPU_PM4_CP_THREAD_CONTROL      = 0x17u,
    GPU_PM4_CP_THREAD_BOTH         = 3u,
    GPU_PM4_CP_CONTEXT_SWITCH_YIELD = 0x6bu,
    GPU_MEMPTRS_FENCE_OFF          = 4u,
    GPU_FENCE_POLL_SLICE_US        = 200u,
    GPU_FENCE_WAIT_SLICE_US        = 4000u,
    GPU_FENCE_WAIT_SLICE_MIN_US    = 500u,
    GPU_FENCE_WAIT_SLICE_MAX_US    = 50000u,
};

static inline uint32_t gpuClampFenceWaitSliceUs(uint32_t us)
{
    if(us<GPU_FENCE_WAIT_SLICE_MIN_US)return GPU_FENCE_WAIT_SLICE_MIN_US;
    if(us>GPU_FENCE_WAIT_SLICE_MAX_US)return GPU_FENCE_WAIT_SLICE_MAX_US;
    return us;
}

#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
static inline uint32_t gpuFenceWaitSliceUs(void)
{
    static uint32_t cached=0u;
    uint32_t v=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(!v) {
        unsigned arg=GPU_FENCE_WAIT_SLICE_US;
        PE_parse_boot_argn("muyu-gpu-fence-slice-us",&arg,sizeof arg);
        v=gpuClampFenceWaitSliceUs(arg);
        __atomic_store_n(&cached,v,__ATOMIC_RELEASE);
    }
    return v;
}
static_assert(A830WaitWaiting==THREAD_WAITING && A830WaitAwakened==THREAD_AWAKENED && A830WaitTimedOut==THREAD_TIMED_OUT &&
              A830WaitInterrupted==THREAD_INTERRUPTED && A830WaitRestart==THREAD_RESTART,"wait results are XNU's");
typedef struct thread_call A830Call;
static inline uint64_t a830Now(void) {return mach_absolute_time();}
static inline uint64_t a830NsToAbs(uint64_t ns) {uint64_t abs=0;nanoseconds_to_absolutetime(ns,&abs);return abs;}
static inline uint64_t a830AbsToNs(uint64_t abs) {uint64_t ns=0;absolutetime_to_nanoseconds(abs,&ns);return ns;}
static inline int a830AssertWait(void *event,uint64_t deadline,bool signals=true,bool exact=false)
{
    const wait_interrupt_t interruptible=signals?THREAD_ABORTSAFE:THREAD_INTERRUPTIBLE;
    if(exact)
        return assert_wait_deadline_with_leeway(static_cast<event_t>(event),interruptible,
                                                TIMEOUT_URGENCY_SYS_CRITICAL,deadline,0);
    return assert_wait_deadline(static_cast<event_t>(event),interruptible,deadline);
}
static inline int a830Block(void) {return thread_block(THREAD_CONTINUE_NULL);}
static inline void a830ClearWait(void) {clear_wait(current_thread(),THREAD_AWAKENED);}
static inline void a830Wakeup(void *event) {thread_wakeup(static_cast<event_t>(event));}
static inline A830Call *a830CallAllocate(A830CallFn function,void *param0)
{
    return thread_call_allocate_with_options(function,param0,THREAD_CALL_PRIORITY_KERNEL_HIGH,THREAD_CALL_OPTIONS_ONCE);
}
static inline bool a830CallEnter(A830Call *call) {return thread_call_enter(call);}
static inline bool a830CallEnterDelayed(A830Call *call,uint64_t deadline) {return thread_call_enter_delayed(call,deadline);}
static inline bool a830CallCancel(A830Call *call) {return thread_call_cancel(call);}
static inline void a830SleepUs(uint32_t microseconds)
{
    if(microseconds>=1000)IOSleep(microseconds/1000);
    if(microseconds%1000)IODelay(microseconds%1000);
}
static inline void a830DelayUs(uint32_t microseconds) {IODelay(microseconds);}
#else
struct A830Call;
uint64_t a830Now(void);
uint64_t a830NsToAbs(uint64_t ns);
uint64_t a830AbsToNs(uint64_t abs);
int a830AssertWait(void *event,uint64_t deadline,bool signals=true);
#if defined(MUYU_GPU_HOST_TEST_EXACT_WAIT)
int a830AssertWait(void *event,uint64_t deadline,bool signals,bool exact);
#else
static inline int a830AssertWait(void *event,uint64_t deadline,bool signals,bool exact)
{
    (void)exact;
    return a830AssertWait(event,deadline,signals);
}
#endif
int a830Block(void);
void a830ClearWait(void);
void a830Wakeup(void *event);
A830Call *a830CallAllocate(A830CallFn function,void *param0);
bool a830CallEnter(A830Call *call);
bool a830CallEnterDelayed(A830Call *call,uint64_t deadline);
bool a830CallCancel(A830Call *call);
void a830SleepUs(uint32_t microseconds);
void a830DelayUs(uint32_t microseconds);
static inline uint32_t gpuFenceWaitSliceUs(void)
{
    return GPU_FENCE_WAIT_SLICE_US;
}
#endif

static inline uint64_t a830DeadlineAfterNs(uint64_t timeout_ns)
{
    if(timeout_ns==UINT64_MAX)return UINT64_MAX;
    const uint64_t now=a830Now(),delta=a830NsToAbs(timeout_ns);
    return delta>UINT64_MAX-now?UINT64_MAX:now+delta;
}
#endif
