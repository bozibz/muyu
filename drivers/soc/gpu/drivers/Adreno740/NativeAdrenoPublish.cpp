/* SPDX-License-Identifier: MIT */
/* IOKit surface for an already-running GPU context. The board code (kits/sheng) brings the GPU up, then hands this file
 * the live VM, submit object, ring, clock and optional timer; one IOService is published and each IOServiceOpen creates a
 * connection that mounts its own NativeAdrenoUserClient core. Every connection of a user process gets its own GPU address space
 * (NativeAdrenoProcessVm: its own page table and ASID, switched into the GPU's context bank for its submissions) and its own queue
 * range on the one ring; there is no fixed number of connections. Closing a connection waits for its own jobs, unmaps and frees
 * everything it created and frees its address space. The board's kernel connection uses the kernel table. A GPU hang is found by msm's
 * hangcheck and restarted through the board's hook; only the client whose submission hung sees its device lost. This is not the Metal
 * or Turnip ABI; it carries NativeAdrenoABI.h unchanged.
 * BO CPU mappings are handed out as uncached physical-range mappings to match the GPU's non-cacheable PTEs.
 * The connection class is named AGXDeviceUserClient on purpose: the original sandbox profiles of the processes that use Metal
 * allow IOServiceOpen for that user-client class name, and nothing else in this system can create one (the Apple AGX kext is
 * never loaded without an Apple GPU), so the name only decides whether the Adreno Metal plugin may open its own driver. */
/* uke macOS 26.5: the render server is WindowServer, not iPadOS backboardd (slot 0, mailbox, cache export, text rows). */
#ifndef UKE_RENDER_SERVER_NAME
#define UKE_RENDER_SERVER_NAME "WindowServer"
#endif
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOUserClient.h>
#include <string.h>
#include "MuyuGpuUbwc.h"
#include <kern/clock.h>
#include <kern/thread.h>
extern "C" kern_return_t clear_wait(thread_t thread, wait_result_t result);
static void refreshStatusPageLocked(void);
static void nativeAdrenoRetireWorker(void *, wait_result_t);
#include "DisplayHold.h"
#include "NativeAdrenoGlBroker.h"
#include "NativeAdrenoMailbox.h"
#include "NativeAdrenoScanoutSync.h"
#include "NativeScanoutClaims.h"
#include "NativeAdrenoSuspendGate.h"
#include "../../MuyuGpuFrameTrace.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoGpuContext.h"
#include "../../core/GpuUserClient.h"
#include "NativeGpuTrace.inc"

extern "C" void proc_selfname(char *, int);
extern "C" volatile uint32_t native_adreno_table_switches[8];
extern "C" volatile uint32_t native_adreno_recover_trace[4];
extern "C" uint32_t native_gpu_restart[4] __attribute__((weak));
/* The plugin's telemetry table (rows of text the Metal bridge keeps), sent as markers: 0xC000|row starts a row, 0x8000|(a<<7)|b appends two characters. */
extern "C" {char native_adreno_metal_rows[48][96];volatile uint32_t native_adreno_metal_rows_seq;}

extern "C" {
/* What the processes that reached this driver did, for the boot diagnostic page. Plain counters and short strings. */
struct NativeAdrenoMetalDiag {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];      /* process names of the latest connections, newest first */
    char reader[3][17];      /* process names that read a registry property of the accelerator, newest first */
    char name_reader[17];    /* latest process that read MetalPluginName specifically */
    char starter[3][17];     /* processes that sent plugin marker 1 (the plugin's initWithAcceleratorPort: started), newest first */
    char report[64];         /* the plugin's own result line (SetMetadata text), latest */
    char report2[64];        /* the plugin's Turnip-phase line (text starting "T " or "W "), latest */
    uint32_t grants;         /* opens granted to the render server by this driver in place of the sandbox verdict (the view in GpuPowerProbe.cpp ends before this) */
} native_adreno_metal_diag;
/* BO CPU views (clientMemoryForType for a BO token): [0] calls, [1] new descriptors, [2] served from the view cache, [3] refused (not a BO / out of
 * resources), [4] last refusal's IOReturn, [5] threads inside now. int-115 showed a backboardd thread in IOConnectMapMemory64 ~650 times a second. */
extern "C" {volatile uint32_t native_adreno_view_diag[6],native_adreno_view_kept;}   /* kept: BoCpuUnmap calls that left the view for another lease */
}

/* The open type the Adreno plugin passes to IOServiceOpen ('AG'); it lets the driver tell the plugin from the original IOGPU library
 * (type 1 plus an API value) and from any other client of the accelerator. */
enum : UInt32 {NativeAdrenoPluginOpenType=0x4147,NativeAdrenoTunnelMagic=0x4e544e4c /* 'NTNL' */};
/* The display hand-off (boot-arg sheng-fb-gpu=1, drivers/GopFramebuffer) reaches the plugin through this already admitted connection: the
 * original sandbox profiles admit this class but not the presenter's own service. Methods 0x7000 + the presenter's NGP_METHOD numbers (mode,
 * wait for a frame, complete it) are forwarded unchanged, without the GPU lock (a wait sleeps); memory type NativeAdrenoScanoutType is the
 * writable scanout. Nothing here touches the GPU. */
enum : UInt32 {NativeAdrenoHandoffBase=0x7000,NativeAdrenoHandoffLast=0x7003,NativeAdrenoScanoutType=0x5343,
               NativeAdrenoHandoffOpenType=0x4148};
/* Turnip read-only retired-fence memstore page (0050-turnip-darwin-retired-fence-memstore.patch, ABI v2). */
enum : uint32_t {
    NativeAdrenoFencePageType=0x464Eu,
    NativeAdrenoFencePageMagic=(uint32_t)('F')<<24|(uint32_t)('N')<<16|(uint32_t)('C')<<8|(uint32_t)('1'),
    NativeAdrenoFencePageVersion=2u,
    NativeAdrenoFenceFlagLost=1u<<0,
    NativeAdrenoFenceFlagPolling=1u<<1,
    NativeAdrenoFenceFlagRecovering=1u<<2
};
struct NativeAdrenoAbiFencePage {
    uint32_t magic,version,retired,flags,epoch,reserved;
};
static_assert(sizeof(NativeAdrenoAbiFencePage)==24,"Native Adreno fence page layout");
static IOBufferMemoryDescriptor *gFencePage=nullptr;
static NativeAdrenoAbiFencePage *gFencePageWords=nullptr;
static IOBufferMemoryDescriptor *gStatusPage=nullptr;
static NativeAdrenoSharedStatus *gStatusPageWords=nullptr;
extern "C" bool native_adreno_status_page_ready(void)
{
    return __atomic_load_n(&gStatusPageWords,__ATOMIC_ACQUIRE)!=nullptr;
}
extern "C" int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
static uint32_t gDpuUbwcScanoutMode = 0u;
static void native_adreno_refresh_dpu_ubwc_scanout_mode(void)
{
    int val = 0;
    size_t len = sizeof(val);
    if (kernel_sysctlbyname("machdep.opd2404_dpu_ubwc_scanout", &val, &len, nullptr, 0) != 0) {
        len = sizeof(val);
        if (kernel_sysctlbyname("hw.unixnu_dpu_ubwc_scanout", &val, &len, nullptr, 0) != 0) {
            len = sizeof(val);
            if (kernel_sysctlbyname("hw.opd2404_dpu_ubwc_scanout", &val, &len, nullptr, 0) != 0) {
                val = 0;
            }
        }
    }
    const uint32_t mode = (val >= 0 && val <= 2) ? static_cast<uint32_t>(val) : 0u;
    __atomic_store_n(&gDpuUbwcScanoutMode, mode, __ATOMIC_RELEASE);
}
extern "C" uint32_t native_adreno_dpu_ubwc_scanout_mode(void)
{
    return __atomic_load_n(&gDpuUbwcScanoutMode, __ATOMIC_ACQUIRE);
}
/* Open type 0x4148 is a connection that serves only the hand-off: it does not mount a GPU core, so it does not need (or take) a
 * GPU connection slot (the Vulkan driver holds one for as long as the Metal device lives). Same class, so the same sandbox admission. */
extern "C" IOReturn native_gop_handoff_call(uint32_t op,task_t task,const void *in,size_t inSize,void *out,size_t outSize);
/* Export (int-147): method NativeAdrenoExportMethod hands one in-order piece of a blob to the board's UFS log (kits/sheng/BootLog.c), which writes
 * the newest complete blob to its export area. The render server sends its pipeline caches this way, so a later image can be built with them.
 * Input: {generation, total, offset, bytes} then the bytes. No GPU state is touched; any connection of the render server may send it. */
enum : UInt32 {NativeAdrenoExportMethod=0x7100,NativeAdrenoExportMaxPiece=3968};
extern "C" int boot_log_export_put(uint32_t generation,uint32_t total,uint32_t offset,const void *data,uint32_t size) __attribute__((weak_import));
extern "C" {volatile uint32_t native_adreno_export_stats[4];}   /* [0] pieces taken, [1] refused, [2] last generation, [3] its total bytes */
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);

/* Mailbox: a last-resort command channel for a sandbox that admits no external-method selector at all. It is one shared page (memory
 * type NativeAdrenoMailboxType through IOConnectMapMemory64, which the selector filter does not cover) and a kernel poller that runs
 * whatever the live connection writes into it. Layout (little endian dwords): +0 magic, +4 request seq, +8 response seq, +12 method,
 * +16 status, +20 input bytes, +24 output bytes, input at +0x40 (max 0x700), output at +0x800 (max 0x700). */
enum : UInt32 {NativeAdrenoMailboxType=0xC0DE,NativeAdrenoMailboxMagic=0x4d41494c /* 'MAIL' */};
namespace {
IOBufferMemoryDescriptor *gMailbox=nullptr;
volatile uint32_t *gMailboxWords=nullptr;
/* OpenGL-over-Metal (AppleMetalOpenGLRenderer) surface broker state.
 * Independent leaf lock: NEVER nested with g.lock, ubwc_lock, or scanout_claim_lock;
 * OSObject::release() is ALWAYS called after dropping gGlSurfaceLock. */
IOLock *gGlSurfaceLock=nullptr;
native_adreno_gl::SurfaceTable<task_t,OSObject> gGlSurfaces{};
volatile bool gPollerStarted=false;
uint32_t gMailboxWait=0; /* IOLockSleep/Wakeup event under g.lock */
volatile uint32_t gMailboxBackoffMaxMs=native_adreno_mailbox::kDefaultBackoffMs; /* default 64 ms adaptive (1=legacy A/B); worst-case added latency = max_ms (1..64 ms) */
native_adreno_mailbox::Stats gMailboxStats{};
static volatile uint32_t gSuspendPaused=0;
static volatile uint32_t gSuspendFailed=0;
static volatile uint32_t gHangcheckPaused=0;
static volatile uint32_t gHangcheckInTick=0;
static volatile uint32_t gMailboxPaused=0;
static volatile uint32_t gMailboxInTick=0;
static uint64_t mailboxNowUs(void)
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000ull;
}
}
extern "C" uint32_t native_adreno_mailbox_backoff_max_ms(void)
{
    return __atomic_load_n(&gMailboxBackoffMaxMs,__ATOMIC_ACQUIRE);
}
extern "C" uint64_t native_adreno_mailbox_calls(void)
{
    return gMailboxStats.callCount();
}
extern "C" uint64_t native_adreno_mailbox_max_lat_us(void)
{
    return gMailboxStats.maxLatencyUs();
}
class AGXDeviceUserClient;
/* The render server's connection serves the mailbox; it is retained while set (under g.lock), so the poller never runs on a freed object. */
static AGXDeviceUserClient *gMailboxOwner=nullptr;
void nativeAdrenoMailboxPoller(void *,wait_result_t);
static IOReturn runCore(AGXDeviceUserClient *,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait,bool fromMailbox=false);
/* Every call into a connection, for the boot export (kernel.gpucalls.bin): when it came in (mach units), microseconds in the driver and
 * of those waiting for the device lock, the ABI method, how long it held the lock (16 us units), the caller's pid, the status, and for an
 * allocation its KiB. The newest 262144; the board's export code allocates the ring once the home screen draws, and no call is recorded
 * before. */
struct NativeAdrenoCallRec {uint64_t entered;uint32_t us,lock_us;uint16_t method,held16;int32_t pid;uint32_t status,kib;};
static_assert(sizeof(NativeAdrenoCallRec)==32,"call record");
extern "C" {NativeAdrenoCallRec *native_adreno_call_ring;volatile uint32_t native_adreno_call_count;int proc_selfpid(void);}
/* A call's lock clock: [0] waited for the lock, [1] held it (mach units), [2] when it was last taken. */
enum {LockWaited,LockHeld,LockSince,LockClockWords};
static void lockTimed(uint64_t *clock);
static void unlockTimed(uint64_t *clock);
/* A large BoAlloc's phases for the boot export (kernel.boalloc.bin, the board fills it with the caller's user stack): microseconds waiting
 * for the lock before the client's limit was read, making the descriptor, wiring its pages, cleaning them, waiting for the lock again,
 * the allocation under the lock, and giving back pages it did not take. flags: 1 write-combined, 2 the prepared pages were taken, 4 they
 * were cleaned outside the lock, 8 prepared at all. spans: the BO's physical runs. Only BOs of 256 KiB and more, once the board sets the
 * hook. */
struct NativeAdrenoBoTrace {uint64_t entered;uint32_t kib,flags,limit_us,create_us,wire_us,clean_us,lock_us,dispatch_us,discard_us,spans;
    int32_t status;uint32_t reserved;};
static_assert(sizeof(NativeAdrenoBoTrace)==56,"bo trace");
extern "C" {void (*native_adreno_bo_hook)(const NativeAdrenoBoTrace *);}
/* BoFrees whose pages were unwired and freed after the lock (the BoFree row of the boot log). */
extern "C" {volatile uint32_t native_adreno_freed_outside;}
extern "C" volatile uint32_t native_adreno_bo_memory[8];   /* NativeAdrenoMemory.cpp: [1] counts the spans of system BOs */

/* The two sandbox gates IOServiceOpen applies after newUserClient (XNU IOUserClient.cpp is_io_service_open_extended): the MACF open check on
 * the client object and the sandbox's filter resolver. They are run here for the caller too, only to record which one refuses it. */
extern "C" int mac_iokit_check_open(void *cred,void *client,unsigned type);
extern "C" void *kauth_cred_get(void);
extern "C" uid_t kauth_getuid(void);
extern const struct io_filter_callbacks *gIOUCFilterCallbacks;

extern "C" volatile uint32_t native_adreno_trace_stage;
extern "C" {
/* One entry per IOServiceOpen of the accelerator (not markers): who, which type, what the two sandbox gates said. */
struct NativeAdrenoOpenRecord {char name[20]; uint32_t type, macf, res, attach, foreign;};
struct NativeAdrenoOpenRecord native_adreno_open_log[8];
volatile uint32_t native_adreno_open_log_count;
/* One row per process name that opened the plugin type (first eight names): opens granted, refused (sandbox, or no address space),
 * closes, the board log row of its live connection (4 the shared row, 0xff none), the highest GPU address its mappings reached (MiB) and its last refusal. */
struct NativeAdrenoClientRecord {char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal;};
struct NativeAdrenoClientRecord native_adreno_client_log[24];   /* uke: 24 (8 filled up before the wallpaper and other agents) */
/* The last text line (the plugin's failure reason) each process other than the render server streamed: process name and a 64-byte line. */
struct NativeAdrenoClientText {char name[20]; char text[64];};
struct NativeAdrenoClientText native_adreno_client_text[24];
/* Why the latest mount of a connection failed: [0] 1 no address space, 2 the core's open, 3 the window scope; [1] its IOReturn; [2] the queue base; [3] failures so far. */
volatile uint32_t native_adreno_mount_fail[4];
/* Processes that read MetalPluginName (the Metal discovery), first twelve names, with counts. */
struct NativeAdrenoAskerRecord {char name[20]; uint32_t reads;};
struct NativeAdrenoAskerRecord native_adreno_metal_askers[12];
}
/* Every user connection's GPU addresses: its own address space from GpuClientVaStart (msm ADRENO_VM_START) to the aperture's end, above
 * the kernel buffers' fixed addresses and the GMEM window that each address space also maps, as msm's per-process VM
 * (adreno_private_vm_size: BIT(ias) - ADRENO_VM_START). A kernel connection (the board's self-test) maps where it likes. */
static uint64_t clientWindowBytes(uint32_t input_bits)
{return input_bits>32 && input_bits<=48?(UINT64_C(1)<<input_bits)-GpuClientVaStart:0;}
/* The board's qcom_scm_set_gpu_smmu_aperture result ([0] availability, [1] the call's x0: 0 is success); [2] the CP switch check's
 * status, [3] the table mode in use. */
extern "C" {volatile uint32_t native_adreno_cp_aperture[4];
/* The CP switch check: the bank's image (NativeAdrenoGpuContext::observeContext) before the switch [0..7] and after it [8..15], and the
 * kit status of each [16], [17]; a fault the switch left latched: FAR lo, hi, FSYNR0 [18..20] and the status after clearing it [21]. */
volatile uint32_t native_adreno_cp_image[22];
/* The newest 8 GPU restarts: [0] sequence, [1..2] time (us), [3] the fence it hung on, [4] status, [5] jobs replayed, [6] stranded << 0 | guilty << 1,
 * [7] why the second ring was given up (0 not). */
volatile uint32_t native_adreno_recover_log[8][12];volatile uint32_t native_adreno_recover_log_count;
/* checkCpSwitch's step results: createVm, probeBuffer, submit, waitAll, readTtbr0 (each 0 when it passed, ffffffff when not reached). */
volatile uint32_t native_adreno_cp_check[6]={0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu,0xffffffffu};}
/* Table switching (NativeAdrenoSubmit): 2 the CP switches in the ring (the default once the board opened the CP's SMMU aperture), 1 the
 * CPU writes TTBR0 with the GPU idle. sheng-gpu-ttbr=1 or 2 forces one. */
static unsigned tableMode()
{
    unsigned mode=native_adreno_cp_aperture[0] && !(native_adreno_cp_aperture[0]>>31) && !native_adreno_cp_aperture[1]?2:1;
    PE_parse_boot_argn("sheng-gpu-ttbr",&mode,sizeof mode);
    return mode==2?2:1;
}

namespace {
void shiftName(char names[3][17]) {
    memcpy(names[2], names[1], 17);
    memcpy(names[1], names[0], 17);
    proc_selfname(names[0], 17);
}
struct SubmitTiming {
    uint64_t start=0,count=0,wait=0,dispatch=0,maxWait=0,maxDispatch=0;
    uint64_t lastSubmit=0,gapSum=0,gapMax=0;
    uint64_t boAlloc=0,boMap=0,boFree=0,getStatus=0;
};
struct SubmitSegTiming {
    uint64_t start=0,count=0,acqSync=0;
    uint64_t waitLock=0,maxWaitLock=0;
    uint64_t retireSync=0,maxRetireSync=0;
    uint64_t publish=0,maxPublish=0;
    uint64_t framed=0,maxFramed=0;
    uint64_t tail=0,maxTail=0;
};
static inline void atomicMaxU64(volatile uint64_t *slot, uint64_t val) {
    uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while (val > cur && !__atomic_compare_exchange_n(slot, &cur, val, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
/* The fence waiters' wake path (runCore's WaitFence, upstream UniXNU/Adreno740):
 * [0] GPU interrupts delivered (native_adreno_gpu_interrupt), [1] those with CP_CACHE_FLUSH_TS (bit 20),
 * [2] completion passes run, [3] waiters woken by completion pass, [4] waits that slept,
 * [5] sleeps ended at caller deadline, [6] waiters woken by periodic hangcheck pass,
 * [7] ring switches triggered or completed during completion passes. */
}
extern "C" {volatile uint64_t native_adreno_fence_wake[8];}
namespace {
struct FenceWaiter {uint32_t fence;bool armed;FenceWaiter *next,*prev;};
struct Published {
    bool published=false;
    NativeAdrenoVm *vm=nullptr;
    NativeAdrenoSubmit *submit=nullptr;
    NativeAdrenoRing *ring=nullptr;
    NativeAdrenoRingClock clock{};
    const NativeAdrenoTimer *timer=nullptr;
    const NativeAdrenoAbiDeviceInfo *info=nullptr;
    IOLock *lock=nullptr;
    IOLock *marker_lock=nullptr;   /* serializes concurrent diagnostic marker streams (0x8000 / 0x7000) without contending on g.lock */
    IOLock *ubwc_lock=nullptr;     /* leaf lock for PA-keyed UBWC scanout registry (lock order: g.lock -> ubwc_lock; never acquire g.lock while holding ubwc_lock) */
    IOLock *scanout_claim_lock=nullptr; /* leaf lock for per-surface scanout handoff claims (lock order: g.lock -> scanout_claim_lock; never reverse) */
    IOLock *wake_lock=nullptr;     /* leaf lock for scanout-release and fence-waiter wakeups (allocated once at publish, never destroyed; strict lock order: g.lock -> g.wake_lock, never reverse) */
    uint32_t scanout_clients=0;
    uint64_t scanout_connection=0;
    uint32_t scanout_latest_fence=0;
    IOService *service=nullptr;
    NativeAdrenoGpuContext *context=nullptr;
    bool rows[4]{};   /* the board log's client rows (NativeAdrenoUserClient::setStatsSlot): 0 the render server, 1..3 the next processes */
    uint32_t next_client=1;   /* queue range n (NativeAdrenoQueueRange) per user connection; range 0 is the kernel connection's */
    bool kernel_client=false;
    uint32_t input_bits=0,output_bits=0;
    uint32_t opened=0,closed=0;
    /* Global fault and restart counts every connection reports (NativeAdrenoUserClient::status adds its own VM's faults). */
    NativeAdrenoStatus status;
    NativeAdrenoRestart restart=nullptr;
    void *restart_cookie=nullptr;
    const volatile uint32_t *irq_seq=nullptr;
    int (*wait_irq)(uint32_t)=nullptr;
    DisplayHoldTracker displayHold{};
    uint32_t displayHoldWait=0;
    uint32_t viewDropWait=0;
    uint64_t displayHoldTicketed=0;
    uint64_t displayHoldSync=0;
    uint64_t displayHoldReq=0;
    uint64_t displayHoldOk=0;
    uint64_t displayHoldRej=0;
    uint32_t displayHoldLastRej=0;
    uint32_t displayHoldLastRejUid=0;
    uint32_t displayHoldLastRejOp=0;
    uint32_t displayHoldLastRejIn=0;
    uint32_t displayHoldLastRejOut=0;
    uint32_t displayHoldRejLoggedMask=0;
    uint32_t displayHoldOkLogged=0;
    uint64_t reportInterval=0;
    uint64_t segReportInterval=0;
    SubmitTiming compositor;   /* under g.lock, all WindowServer connections */
    SubmitSegTiming submitSegs; /* under g.lock, gated by ca-metal-stats=1 or MUYU_GPU_TRACE_ON() */
    volatile uint64_t wsWaitCount=0,wsWaitUsSum=0,wsWaitUsMax=0,wsWaitFast=0;
    volatile uint64_t wsBoImport=0,wsMemCount=0,wsMemUsSum=0,wsMemUsMax=0;
    volatile uint64_t wsSubmitTotal=0;
    volatile uint32_t wsLastFence=0;
    volatile uint32_t retirePending=0,lastSwRetired=0;
    volatile uint64_t retireKickAbs=0;
    volatile bool retireWorkerArmed=false;
    FenceWaiter *waiters=nullptr;
    volatile bool interrupts=false;
    bool wake_by_interrupt=true;
    bool retire_in_flight=false;
} g;
}
extern "C" void native_adreno_set_mailbox_backoff_max_ms(uint32_t maxMs)
{
    const uint32_t clamped=native_adreno_mailbox::clampBackoffMaxMs(int(maxMs));
    __atomic_store_n(&gMailboxBackoffMaxMs,clamped,__ATOMIC_RELEASE);
    if(g.lock) {
        IOLockLock(g.lock);
        IOLockWakeup(g.lock,&gMailboxWait,false);
        IOLockUnlock(g.lock);
    }
}
/* Two-phase unlocked completion cache maintenance counters: [0] unlocked batches, [1] acquired items,
 * [2] lock-sleeps waiting for in-flight retire, [3] inline zero-maint retires. */
extern "C" {volatile uint64_t native_adreno_retire_unlocked[4];}
static void waitRetireIdleLocked()
{
    while(g.retire_in_flight) {
        native_adreno_retire_unlocked[2]=native_adreno_retire_unlocked[2]+1;
        IOLockSleep(g.lock,&g.retire_in_flight,THREAD_UNINT);
    }
}
/* Bounded wait for caller-timed WaitFence paths: returns true iff g.retire_in_flight cleared before deadline. */
static bool waitRetireIdleLockedDeadline(uint64_t deadline_abs)
{
    while(g.retire_in_flight) {
        native_adreno_retire_unlocked[2]=native_adreno_retire_unlocked[2]+1;
        if(IOLockSleepDeadline(g.lock,&g.retire_in_flight,deadline_abs,THREAD_UNINT)==THREAD_TIMED_OUT)
            return !g.retire_in_flight;
    }
    return true;
}
/* GPU hangs (msm hangcheck, NativeAdrenoSubmit::hangCheck) and restarts: [0] hangs, [1] restarts, [2] failed restarts, [3] the last hung
 * fence, [4] the last restart's IOReturn, [5] submissions replayed so far, [6] hangs with a guilty job, [7] hangs of the kernel's own VM. */
extern "C" {volatile uint32_t native_adreno_recovery[8];}
/* SMMU context faults ended before a restart (NativeAdrenoGpuContext::endFault): [0] how many, then the last one's FSR, FAR lo, FAR hi,
 * FSYNR0. A latched FSR fails every later table operation's proof of the bank, so a restart that left it would poison the tables. */
extern "C" {volatile uint32_t native_adreno_recovery_fault[5];}
/* The board's GPU restart (a6xx_recover's reset and hw_init), installed before or after publication. */
extern "C" void native_adreno_set_restart(NativeAdrenoRestart restart,void *cookie)
{
    if(g.lock)IOLockLock(g.lock);
    g.restart=restart;g.restart_cookie=cookie;
    if(g.lock)IOLockUnlock(g.lock);
}
extern "C" void native_adreno_set_irq_wait(const volatile uint32_t *irq_seq,int (*wait_irq)(uint32_t))
{
    if(g.lock)IOLockLock(g.lock);
    g.irq_seq=irq_seq;g.wait_irq=wait_irq;
    if(g.submit)
        g.submit->setDeferSubmitAcquire(__atomic_load_n(&g.retireWorkerArmed,__ATOMIC_ACQUIRE) && g.irq_seq!=nullptr);
    if(__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))refreshStatusPageLocked();
    if(g.lock)IOLockUnlock(g.lock);
}
static uint32_t wakeReadyWaitersLocked(bool wakeAll=false)
{
    if(!g.wake_lock)return 0u;
    uint32_t woken=0u;
    IOLockLock(g.wake_lock);
    for(FenceWaiter *w=g.waiters;w;w=w->next) {
        if(!w->armed)continue;
        if(wakeAll || !g.submit || !g.submit->fencePending(w->fence)) {
            w->armed=false;
            ++woken;
            IOLockWakeup(g.wake_lock,w,false);
        }
    }
    IOLockUnlock(g.wake_lock);
    return woken;
}
static void refreshStatusPageLocked(void)
{
    NativeAdrenoSharedStatus *const sp=__atomic_load_n(&gStatusPageWords,__ATOMIC_ACQUIRE);
    if(!sp || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))return;
    const NativeAdrenoStatusCounts counts=g.status.counts();
    const bool poisoned=!g.submit || g.submit->poisoned();
    uint32_t sub=0,swRet=0,rSw[2]={0,0};
    const bool haveProg=!poisoned && g.submit->softwareProgress(&sub,&swRet,rSw);
    if(haveProg)__atomic_store_n(&g.lastSwRetired,swRet,__ATOMIC_RELEASE);
    const bool irqRetire=__atomic_load_n(&g.retireWorkerArmed,__ATOMIC_ACQUIRE) &&
        (g.irq_seq!=nullptr || (__atomic_load_n(&g.interrupts,__ATOMIC_ACQUIRE) && g.wake_by_interrupt));
    uint32_t flags=(poisoned?NativeAdrenoStatusFlagPoisoned:0u)|
        ((g.submit && g.submit->preemption() && !g.submit->preemptDead())?NativeAdrenoStatusFlagPreemption:0u)|
        (irqRetire?NativeAdrenoStatusFlagIrqRetire:0u);
    const uint32_t seq=sp->seq;
    __atomic_store_n(&sp->seq,seq+1u,__ATOMIC_RELAXED);
    __asm__ volatile("dmb ishst":::"memory");
    __atomic_store_n(&sp->flags,flags,__ATOMIC_RELAXED);
    if(haveProg) {
        __atomic_store_n(&sp->submitted,sub,__ATOMIC_RELAXED);
        __atomic_store_n(&sp->global_retired,swRet,__ATOMIC_RELAXED);
        __atomic_store_n(&sp->ring_retired[0],rSw[0],__ATOMIC_RELAXED);
        __atomic_store_n(&sp->ring_retired[1],rSw[1],__ATOMIC_RELAXED);
    }
    __atomic_store_n(&sp->fault_epoch,uint32_t(counts.faults),__ATOMIC_RELAXED);
    __atomic_store_n(&sp->suspends,uint32_t(counts.suspends),__ATOMIC_RELAXED);
    __atomic_store_n(&sp->recovery_epoch,native_adreno_recovery[1],__ATOMIC_RELAXED);
    __atomic_store_n(&sp->seq,seq+2u,__ATOMIC_RELEASE);
}
static void fencePageAfterRecoveryLocked(bool ok)
{
    NativeAdrenoAbiFencePage *const fp=__atomic_load_n(&gFencePageWords,__ATOMIC_ACQUIRE);
    if(fp) {
        if(!ok || !g.submit || g.submit->poisoned()) {
            __atomic_store_n(&fp->flags,NativeAdrenoFenceFlagLost,__ATOMIC_RELEASE);
            __atomic_add_fetch(&fp->epoch,1u,__ATOMIC_RELEASE);
        } else {
            uint32_t sub=0,ret=0;
            if(g.submit->fenceProgressLockless(&sub,&ret) && ret)
                __atomic_store_n(&fp->retired,ret,__ATOMIC_RELEASE);
            __atomic_add_fetch(&fp->epoch,1u,__ATOMIC_RELEASE);
            __atomic_store_n(&fp->flags,0u,__ATOMIC_RELEASE);
        }
    }
    if(g.lock)IOLockWakeup(g.lock,&g.displayHoldWait,false);
}
extern "C" void native_adreno_fence_page_after_recovery(bool ok)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit)return;
    if(g.lock)IOLockLock(g.lock);
    fencePageAfterRecoveryLocked(ok);
    refreshStatusPageLocked();
    if(g.lock)IOLockUnlock(g.lock);
}
extern "C" void native_adreno_fence_page_refresh(void)
{
    NativeAdrenoAbiFencePage *const fp=__atomic_load_n(&gFencePageWords,__ATOMIC_ACQUIRE);
    if(!fp || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit)return;
    if(g.submit->poisoned()) {
        uint32_t fl=__atomic_load_n(&fp->flags,__ATOMIC_ACQUIRE);
        while(!(fl&NativeAdrenoFenceFlagLost)) {
            if(__atomic_compare_exchange_n(&fp->flags,&fl,NativeAdrenoFenceFlagLost,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)) {
                __atomic_add_fetch(&fp->epoch,1u,__ATOMIC_RELEASE);
                break;
            }
        }
        return;
    }
    if(__atomic_load_n(&fp->flags,__ATOMIC_ACQUIRE)!=0u)return;
    uint32_t submitted=0,retired=0;
    if(!g.submit->fenceProgressLockless(&submitted,&retired) || !retired)return;
    uint32_t cur=__atomic_load_n(&fp->retired,__ATOMIC_ACQUIRE);
    while((cur==0u || (int32_t)(retired-cur)>0) &&
          __atomic_load_n(&fp->flags,__ATOMIC_ACQUIRE)==0u &&
          !__atomic_compare_exchange_n(&fp->retired,&cur,retired,true,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)) {}
}
/* msm's hangcheck timer: every DRM_MSM_HANGCHECK_DEFAULT_PERIOD (500 ms, msm_gpu.h) the ring is checked for progress; a hang restarts the
 * GPU through the board's hook and replays the other submissions (recover_worker). Without a hook a hang is only counted. */
static void nativeAdrenoHangcheck(void *,wait_result_t)
{
    for(;;) {
        IOSleep(500);
        if(__atomic_load_n(&gHangcheckPaused,__ATOMIC_SEQ_CST))continue;
        __atomic_fetch_add(&gHangcheckInTick,1u,__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&gHangcheckPaused,__ATOMIC_SEQ_CST)) {
            __atomic_fetch_sub(&gHangcheckInTick,1u,__ATOMIC_RELEASE);
            continue;
        }
        IOLockLock(g.lock);
        waitRetireIdleLocked();
        bool hung=false;
        if(g.submit && !g.submit->hangCheck(&hung) && hung) {
            native_adreno_recovery[0]=native_adreno_recovery[0]+1;
            if(g.restart) {
                NativeAdrenoAbiFencePage *const fp=__atomic_load_n(&gFencePageWords,__ATOMIC_ACQUIRE);
                if(fp) {
                    __atomic_store_n(&fp->flags,NativeAdrenoFenceFlagRecovering,__ATOMIC_RELEASE);
                    __atomic_add_fetch(&fp->epoch,1u,__ATOMIC_RELEASE);
                }
                uint32_t fault[4]={};
                if(g.context && !g.context->endFault(fault) && fault[0]) {
                    native_adreno_recovery_fault[0]=native_adreno_recovery_fault[0]+1;
                    for(unsigned i=0;i<4;++i)native_adreno_recovery_fault[1+i]=fault[i];
                }
                NativeAdrenoRecovery result{};
                const IOReturn status=g.submit->recover(g.restart,g.restart_cookie,&g.clock,&result);
                fencePageAfterRecoveryLocked(status==kIOReturnSuccess && !g.submit->poisoned());
                native_adreno_recovery[3]=result.fence;native_adreno_recovery[4]=uint32_t(status?status:result.status);
                native_adreno_recovery[5]=native_adreno_recovery[5]+result.replayed;
                if(result.guilty)native_adreno_recovery[6]=native_adreno_recovery[6]+1;
                if(result.guilty==g.vm)native_adreno_recovery[7]=native_adreno_recovery[7]+1;
                if(status)native_adreno_recovery[2]=native_adreno_recovery[2]+1;
                else native_adreno_recovery[1]=native_adreno_recovery[1]+1;
                /* Only a GPU that did not come back is everyone's loss; after a restart every client goes on, as Metal's do. */
                {
                    const uint32_t n=native_adreno_recover_log_count;volatile uint32_t *row=native_adreno_recover_log[n&7];
                    const uint64_t now=g.clock.now_us?g.clock.now_us(g.clock.cookie):0;
                    row[0]=n+1;row[1]=uint32_t(now);row[2]=uint32_t(now>>32);row[3]=result.fence;row[4]=uint32_t(status?status:result.status);
                    row[5]=result.replayed;row[6]=(g.submit->lastRecoveryStranded()?1u:0u)|(result.guilty?2u:0u);row[7]=g.submit->deadReason();
                    for(unsigned i=0;i<4;++i)row[8+i]=g.submit->recoveryInfo(i);
                    native_adreno_recover_log_count=n+1;
                    const uint32_t *const rst=native_gpu_restart;
                    const uint32_t rstCnt=rst?rst[0]:0u,rstStep=rst?rst[1]:0u,rstSt=rst?rst[2]:0u,rstRbbm=rst?rst[3]:0u;
                    IOLog("NativeAdreno recovery: n=%u fence=%u status=%x rstat=%x trace=%u/%x rst=%u/%u/%x/%x replay=%u flags=%x dead=%u info=%x/%x/%x/%x fsr=%x far=%x/%x syn=%x\n",
                          row[0],row[3],row[4],uint32_t(result.status),
                          native_adreno_recover_trace[0],native_adreno_recover_trace[1],
                          rstCnt,rstStep,rstSt,rstRbbm,
                          row[5],row[6],row[7],row[8],row[9],row[10],row[11],
                          fault[0],fault[1],fault[2],fault[3]);
                }
                if(status)g.status.noteFault();
                if(!status)g.status.noteSuspend();
            }
            refreshStatusPageLocked();
        }
        const uint32_t periodicWoken=wakeReadyWaitersLocked(g.submit && g.submit->poisoned());
        if(periodicWoken)native_adreno_fence_wake[6]=native_adreno_fence_wake[6]+periodicWoken;
        IOLockUnlock(g.lock);
        __atomic_fetch_sub(&gHangcheckInTick,1u,__ATOMIC_RELEASE);
    }
}

class NativeAdrenoGpuPublished : public IOService {
    OSDeclareDefaultStructors(NativeAdrenoGpuPublished)
public:
    IOReturn newUserClient(task_t owningTask,void *securityID,UInt32 type,
        OSDictionary *properties,IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished,IOService)

class AGXDeviceUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AGXDeviceUserClient)
    GpuTurnipSession *turnip_=nullptr;       /* non-null iff opened for TurnipMetal (GpuOpenType = 0x41330000 | GpuAbiVersion) */
    bool live_=false;
    bool closing_=false;
    bool handoffOnly_=false;
    bool kernel_=false;
    bool isCompositor_=false;
    bool glSurfaceOnly_=false;
    bool glBrokerUsed_=false;
    bool glClosed_=false;
    task_t owningTask_=nullptr;
    uint32_t surfaceSid_=0;
    bool scanoutProducer_=false;
    task_t scanoutTask_=nullptr;
    uint64_t lastScanoutCommand_=0;
    NativeAdrenoUserClient *core_=nullptr;   /* own core; deleted in free(), so a call that raced the close sees live_ false, never freed memory */
    NativeAdrenoProcessVm *space_=nullptr;   /* a user connection's own address space */
    unsigned row_=4;
    char name_[20]{};
    /* One user-view descriptor per BO token, reused by every clientMemoryForType call. IOConnectUnmapMemory64 asks clientMemoryForType for
     * the descriptor again and unmaps only a mapping that belongs to THAT descriptor (kIOMapReference); a fresh descriptor per call made the
     * unmap a silent no-op, the user PTEs outlived BoCpuUnmap, and BoFree handed pages with a live user mapping to the VM:
     * pmap_assert_free panicked the freeing core and the panic screen parked it (the "BoFree hang", dead touch). */
    struct View {uint32_t token;IOOptionBits options;IOMemoryDescriptor *descriptor;bool dropping;};
    /* One view per live BO token. The cache holds every BO the client has (it grows with the tokens): a BO whose view is not cached makes
     * IOConnectUnmapMemory64 (which asks clientMemoryForType again) a no-op, the user mapping outlives BoFree and the freed pages panic
     * pmap_assert_free. A cache of 64 held until the render server's hundreds of mapped BOs (int-087). */
    /* A token is its BO's entry index plus one, so it names its own slot (a walk over every slot ran on each CPU map and unmap). */
    View *viewSlot(uint32_t token) {return views_ && token && token<=view_capacity_?&views_[token-1]:nullptr;}
    View *views_=nullptr;   /* on the heap, grown to the highest token (growViews) */
    size_t view_capacity_=0;
    bool growViews(uint32_t token);
    void dropViews(uint32_t token);
    static IOReturn action(OSObject *target,void *reference,IOExternalMethodArguments *arguments);
    IOReturn displayHoldCall(const void *input,size_t input_size,void *output,size_t output_size);
    IOReturn run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size);
    IOReturn runTimed(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait);
public:
    void setHandoffOnly() {handoffOnly_=true;proc_selfname(name_,sizeof name_);isCompositor_=!strncmp(name_,UKE_RENDER_SERVER_NAME,sizeof name_);}
    void setGlSurfaceOnly(task_t task) {glSurfaceOnly_=true;owningTask_=task;}
    void releaseGlSurfaceState();
    IOReturn handleGlSurfaceMethod(uint32_t selector,IOExternalMethodArguments *arguments);
    IOReturn mountTurnip(task_t task);
    bool mount(bool kernel);
    friend IOReturn runCore(AGXDeviceUserClient *,uint32_t,const void *,size_t,void *,size_t,uint64_t *,bool);
    friend void nativeAdrenoMailboxPoller(void *,wait_result_t);
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOUserClient)

void nativeAdrenoMailboxPoller(void *,wait_result_t)
{
    thread_set_thread_name(current_thread(),"sheng-gpu-mailbox");
    native_adreno_mailbox::Backoff backoff{};
    const AGXDeviceUserClient *lastOwner=nullptr;
    for(;;) {
        const uint32_t maxMs=__atomic_load_n(&gMailboxBackoffMaxMs,__ATOMIC_ACQUIRE);
        const auto preWait=native_adreno_suspend_gate::mailboxPreTickWait(
            __atomic_load_n(&gMailboxPaused,__ATOMIC_ACQUIRE)!=0u,
            __atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE)!=0u,
            __atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE)!=0u);
        if(preWait!=native_adreno_suspend_gate::MailboxWait::None) {
            IOLockLock(g.lock);
            for(;;) {
                const auto curWait=native_adreno_suspend_gate::mailboxPreTickWait(
                    __atomic_load_n(&gMailboxPaused,__ATOMIC_ACQUIRE)!=0u,
                    __atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE)!=0u,
                    __atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE)!=0u);
                if(curWait==native_adreno_suspend_gate::MailboxWait::WaitMailbox)
                    IOLockSleep(g.lock,&gMailboxWait,THREAD_UNINT);
                else if(curWait==native_adreno_suspend_gate::MailboxWait::WaitSuspend)
                    IOLockSleep(g.lock,const_cast<uint32_t *>(&gSuspendPaused),THREAD_UNINT);
                else
                    break;
            }
            IOLockUnlock(g.lock);
            backoff.reset();
            continue;
        }
        if(!native_adreno_mailbox::adaptiveEnabled(maxMs)) {
            backoff.reset();
            IOSleep(1); // no-poll-exempt: explicit 1 ms A/B baseline mode when machdep.muyu_gpu_mailbox_backoff_max_ms=1
            volatile uint32_t *words=__atomic_load_n(&gMailboxWords,__ATOMIC_ACQUIRE);
            const AGXDeviceUserClient *curOwner=__atomic_load_n(&gMailboxOwner,__ATOMIC_ACQUIRE);
            lastOwner=curOwner;
            if(!curOwner || !words)continue;
        } else {
            IOLockLock(g.lock);
            while(native_adreno_mailbox::adaptiveEnabled(__atomic_load_n(&gMailboxBackoffMaxMs,__ATOMIC_ACQUIRE)) &&
                  (!gMailboxOwner || !gMailboxWords)) {
                backoff.reset();
                lastOwner=nullptr;
                IOLockSleep(g.lock,&gMailboxWait,THREAD_UNINT);
            }
            const uint32_t curMax=__atomic_load_n(&gMailboxBackoffMaxMs,__ATOMIC_ACQUIRE);
            if(!native_adreno_mailbox::adaptiveEnabled(curMax)) {
                backoff.reset();
                IOLockUnlock(g.lock);
                continue;
            }
            if(gMailboxOwner!=lastOwner) {
                backoff.reset();
                lastOwner=gMailboxOwner;
            }
            volatile uint32_t *const waitWords=gMailboxWords;
            const AGXDeviceUserClient *const waitOwner=gMailboxOwner;
            const uint32_t req=__atomic_load_n(&waitWords[1],__ATOMIC_ACQUIRE);
            const uint32_t resp=__atomic_load_n(&waitWords[2],__ATOMIC_RELAXED);
            if(req==resp) {
                AbsoluteTime deadline=0;
                clock_interval_to_deadline(backoff.nextSleepMs(curMax),kMillisecondScale,&deadline);
                const wait_result_t waitRes=IOLockSleepDeadline(g.lock,&gMailboxWait,deadline,THREAD_UNINT);
                const bool timedOut=(waitRes==THREAD_TIMED_OUT);
                const bool ownerChanged=(gMailboxOwner!=waitOwner || gMailboxWords!=waitWords);
                const bool hasNewRequest=(!ownerChanged && gMailboxWords &&
                    __atomic_load_n(&gMailboxWords[1],__ATOMIC_ACQUIRE)!=__atomic_load_n(&gMailboxWords[2],__ATOMIC_RELAXED));
                backoff.onWaitDone(timedOut,hasNewRequest,ownerChanged,curMax);
                if(ownerChanged)lastOwner=gMailboxOwner;
                IOLockUnlock(g.lock);
                continue;
            }
            IOLockUnlock(g.lock);
        }
        volatile uint32_t *words=__atomic_load_n(&gMailboxWords,__ATOMIC_ACQUIRE);
        if(!__atomic_load_n(&gMailboxOwner,__ATOMIC_ACQUIRE) || !words)continue;
        /* Acquire load of request sequence orders payload reads after userland's store-release. */
        const uint32_t request=__atomic_load_n(&words[1],__ATOMIC_ACQUIRE);
        const uint32_t response=__atomic_load_n(&words[2],__ATOMIC_RELAXED);
        if(request==response)continue;
        const uint64_t reqStartUs=mailboxNowUs();
        struct MailboxTickGuard {
            bool active=false;
            MailboxTickGuard() {
                __atomic_fetch_add(&gMailboxInTick,1u,__ATOMIC_SEQ_CST);
                if(__atomic_load_n(&gMailboxPaused,__ATOMIC_SEQ_CST)) {
                    __atomic_fetch_sub(&gMailboxInTick,1u,__ATOMIC_RELEASE);
                    return;
                }
                active=true;
            }
            ~MailboxTickGuard() {
                if(active)__atomic_fetch_sub(&gMailboxInTick,1u,__ATOMIC_RELEASE);
            }
        } tickGuard;
        if(!tickGuard.active)continue;
        backoff.onRequest();
        const uint32_t method=words[3],in_size=words[5],out_size=words[6];
        IOReturn status=kIOReturnBadArgument;
        static uint8_t output[0x700];
        AGXDeviceUserClient *owner=nullptr;
        IOLockLock(g.lock);
        owner=gMailboxOwner;
        if(owner)owner->retain();
        IOLockUnlock(g.lock);
        if(!owner)continue;
        if(in_size<=0x700 && out_size<=0x700) {
            static uint8_t input[0x700];
            memcpy(input,const_cast<uint32_t *>(words)+0x10,in_size);
            status=runCore(owner,method,input,in_size,output,out_size,nullptr,true);
        }
        /* Publish the reply only if this connection still owns the mailbox (a restarted WindowServer resets words). */
        IOLockLock(g.lock);
        const bool sameOwner=(gMailboxOwner==owner);
        if(sameOwner) {
            if(!status && out_size<=0x700)memcpy(const_cast<uint32_t *>(words)+0x200,output,out_size);
            __atomic_fetch_add(&native_adreno_metal_diag.mb_calls,1,__ATOMIC_RELAXED);
            words[4]=uint32_t(status);
            __asm__ volatile("dmb sy" ::: "memory");
            __atomic_store_n(&words[2],request,__ATOMIC_RELEASE);
            __asm__ volatile("dmb sy" ::: "memory");
            const uint64_t nowUs=mailboxNowUs();
            gMailboxStats.recordCall(nowUs>=reqStartUs?nowUs-reqStartUs:0ull);
        }
        IOLockUnlock(g.lock);
        owner->release();
    }
}

/* Per-surface scanout sync + exact handoff claims (UniXNU/Adreno740 29ae992/9bf9160 + TongHuaQWQ/macOS-ForUke NativeScanoutClaims.h). */
extern "C" {
volatile uint32_t native_adreno_scanout_waits[7];
}
static native_adreno_scanout::RecoveryDrain gScanoutRecoveryDrain{};
static native_adreno_scanout::PageIndex gScanoutWriterPages{};
static NativeScanoutClaims gScanoutClaims{};
static NativeGpuScanoutFence gScanoutSubmits[128]{};
static bool scanoutEpochMatchesLocked(const NativeGpuScanoutFence &fence)
{
    const NativeAdrenoStatusCounts c=g.status.counts();
    return fence.connection==g.scanout_connection && fence.faults==c.faults && fence.suspends==c.suspends;
}
static void resetScanoutClaimsLocked()
{
    if(!g.scanout_claim_lock)return;
    IOLockLock(g.scanout_claim_lock);
    gScanoutClaims.reset();
    IOLockUnlock(g.scanout_claim_lock);
}
/* The client log row of name (created for the first eight names); null when the table is full. Under g.lock. */
static NativeAdrenoClientRecord *clientRecord(const char *name)
{
    for(auto &record:native_adreno_client_log) {
        if(!record.name[0]) {strlcpy(record.name,name,sizeof record.name);record.slot=0xff;return &record;}
        if(!strncmp(record.name,name,sizeof record.name))return &record;
    }
    return nullptr;
}
bool AGXDeviceUserClient::mount(bool kernel)
{
    proc_selfname(name_,sizeof name_);
    isCompositor_=!kernel && !strncmp(name_,UKE_RENDER_SERVER_NAME,sizeof name_);
    NativeAdrenoUserClient *core=new NativeAdrenoUserClient;
    if(!core)return false;
    IOLockLock(g.lock);
    bool ok=false;
    const bool server=!kernel && !strncmp(name_,UKE_RENDER_SERVER_NAME,sizeof name_);
    NativeAdrenoProcessVm *space=nullptr;
    IOReturn opened=kIOReturnSuccess;
    if(kernel)opened=g.kernel_client?kIOReturnBusy:kIOReturnSuccess;
    else opened=g.context?g.context->createVm(&space):kIOReturnNotReady;
    NativeAdrenoVm *vm=kernel?g.vm:space?space->vm():nullptr;
    if(!opened && !vm)opened=kIOReturnNotReady;
    if(!opened)opened=core->open(NativeAdrenoAbiVersion,vm,g.submit,g.ring,g.input_bits,g.output_bits);
    if(opened!=kIOReturnSuccess) {native_adreno_mount_fail[0]=space?2:1;native_adreno_mount_fail[1]=uint32_t(opened);native_adreno_mount_fail[2]=0;native_adreno_mount_fail[3]=native_adreno_mount_fail[3]+1;}
    if(opened==kIOReturnSuccess) {
        if(g.timer)core->attachTimer(g.timer);
        if(g.info)core->attachDeviceInfo(g.info);
        core->attachStatus(&g.status);
        /* Queue ranges: the kernel connection keeps range 0; each user connection a range of its own, never reused while the system runs. */
        uint64_t base=0;
        IOReturn scoped=kIOReturnSuccess;
        if(!kernel) {
            base=(uint64_t)g.next_client*NativeAdrenoQueueRange;
            const uint64_t window=clientWindowBytes(g.input_bits);
            scoped=!g.next_client || !window?kIOReturnNoResources:core->setScope(base,GpuClientVaStart,window);
        } else scoped=core->setScope(0,0,0);
        if(scoped==kIOReturnSuccess) {
            if(!kernel)++g.next_client;
            unsigned row=4;
            if(server && !g.rows[0])row=0;
            for(unsigned i=1;!server && row==4 && i<4;++i)if(!g.rows[i])row=i;
            if(row<4)g.rows[row]=true;
            core->setStatsSlot(row);
            core->setRenderServer(server);
            if(!kernel) {
                vm->setRenderServer(server);
                vm->setGlobalImportIndex(g.submit->globalImportIndex());
            }
            core_=core;core=nullptr;space_=space;space=nullptr;row_=row;kernel_=kernel;
            if(server && !kernel) {
                scanoutProducer_=true;
                scanoutTask_=current_task();
                ++g.scanout_clients;
                ++g.scanout_connection;
                g.scanout_latest_fence=0;
                resetScanoutClaimsLocked();
            }
            __atomic_store_n(&live_,true,__ATOMIC_RELEASE);ok=true;
            if(kernel)g.kernel_client=true;
            ++g.opened;
            if(NativeAdrenoClientRecord *record=clientRecord(name_))record->slot=row;
        } else {
            native_adreno_mount_fail[0]=3;native_adreno_mount_fail[1]=uint32_t(scoped);native_adreno_mount_fail[2]=uint32_t(base>>32);native_adreno_mount_fail[3]=native_adreno_mount_fail[3]+1;
            core->releaseAll(&g.clock,0);
        }
    }
    /* Not used by any core (a failed open or scope): nothing of it reached the GPU. */
    if(space && g.context->destroyVm(space)) {}
    /* The mailbox page and its poller serve the render server's connection only.
     * Release any superseded gMailboxOwner AFTER dropping g.lock so AGXDeviceUserClient::free() cannot re-enter g.lock. */
    AGXDeviceUserClient *oldMailbox=nullptr;
    if(ok && server && row_==0) {
        oldMailbox=gMailboxOwner;
        __atomic_store_n(&gMailboxOwner,(AGXDeviceUserClient *)nullptr,__ATOMIC_RELEASE);
        __asm__ volatile("dmb ish" ::: "memory");
        if(!gMailbox) {
            /* A whole kernel page: a smaller kernel buffer can share its page with other kernel data, and the client view maps whole pages. */
            gMailbox=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,NativeAdrenoCpuPageBytes(),NativeAdrenoCpuPageBytes());
            if(gMailbox) {
                volatile uint32_t *words=static_cast<volatile uint32_t *>(gMailbox->getBytesNoCopy());
                memset(const_cast<uint32_t *>(words),0,4096);
                __atomic_store_n(&gMailboxWords,words,__ATOMIC_RELEASE);
            }
        }
        if(gMailboxWords) {
            memset(const_cast<uint32_t *>(gMailboxWords),0,4096);
            gMailboxWords[0]=NativeAdrenoMailboxMagic;
            __asm__ volatile("dmb ish" ::: "memory");
        }
        retain();__atomic_store_n(&gMailboxOwner,this,__ATOMIC_RELEASE);
        IOLockWakeup(g.lock,&gMailboxWait,false);
    }
    IOLockUnlock(g.lock);
    if(oldMailbox)oldMailbox->release();
    if(core)delete core;
    return ok;
}
/* Removes the cached view(s) of token (0 = all) and tears down every user mapping of them, so the BO's pages are never freed while a user
 * PTE still points at them, whether or not the client unmapped. */
void AGXDeviceUserClient::dropViews(uint32_t token)
{
    for(;;) {
        IOMemoryDescriptor *view=nullptr;
        uint32_t dropped_token=0;
        IOLockLock(g.lock);
        if(token) {
            for(;;) {
                View *v=viewSlot(token);
                if(v && v->dropping) {IOLockSleep(g.lock,&g.viewDropWait,THREAD_UNINT);continue;}
                if(v && v->descriptor && v->token==token) {
                    view=v->descriptor;v->descriptor=nullptr;v->token=0;v->options=0;v->dropping=true;dropped_token=token;
                }
                break;
            }
        } else if(views_) {
            for(;;) {
                bool busy=false;
                for(size_t i=0;i<view_capacity_;++i) {
                    View &v=views_[i];
                    if(v.dropping) {busy=true;continue;}
                    if(v.descriptor) {
                        view=v.descriptor;v.descriptor=nullptr;v.token=0;v.options=0;v.dropping=true;dropped_token=uint32_t(i+1);break;
                    }
                }
                if(!view && busy) {IOLockSleep(g.lock,&g.viewDropWait,THREAD_UNINT);continue;}
                break;
            }
        }
        IOLockUnlock(g.lock);
        if(!view)return;
        /* IOUserClient::removeMappingForDescriptor removes the map from the client's mapping table and returns a +1
         * reference. Releasing every returned map tears down the user range and drops its vm_map reference,
         * preventing dead clients from pinning pmaps/ASIDs (UniXNU/Adreno740 PR #35 / 6ef4b949). */
        while(IOMemoryMap *map=removeMappingForDescriptor(view)) {
            __atomic_fetch_add(&native_adreno_metal_diag.forced_unmaps,1,__ATOMIC_RELAXED);
            map->release();
        }
        view->release();
        IOLockLock(g.lock);
        if(View *v=viewSlot(dropped_token))v->dropping=false;
        IOLockWakeup(g.lock,&g.viewDropWait,false);
        IOLockUnlock(g.lock);
    }
}
/* Room for token's view slot (tokens are entry indices plus one, so they stay below the client's object count). */
bool AGXDeviceUserClient::growViews(uint32_t token)
{
    if(!token)return true;
    if(token<=view_capacity_)return true;
    size_t size=view_capacity_?view_capacity_:64;
    while(size<token)size*=2;
    View *made=IONewZero(View,size);
    if(!made)return false;
    for(size_t i=0;i<view_capacity_;++i)made[i]=views_[i];
    if(views_)IODelete(views_,View,view_capacity_);
    views_=made;view_capacity_=size;
    return true;
}
IOReturn AGXDeviceUserClient::mountTurnip(task_t task)
{
    auto *session=new GpuTurnipSession;
    if(!session)return kIOReturnNoMemory;
    const IOReturn status=session->mount(task);
    if(status) {
        session->teardown();
        delete session;
        return status;
    }
    turnip_=session;
    return kIOReturnSuccess;
}
IOReturn AGXDeviceUserClient::clientClose()
{
    if(turnip_) {
        turnip_->close();
        terminate();
        return kIOReturnSuccess;
    }
    if(glSurfaceOnly_) {
        releaseGlSurfaceState();
        terminate();
        return kIOReturnSuccess;
    }
    IOLockLock(g.lock);
    __atomic_store_n(&closing_,true,__ATOMIC_RELEASE);
    IOLockUnlock(g.lock);
    dropViews(0);
    IOLockLock(g.lock);
    if(__atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE)) {
        uint64_t dl=0;
        clock_interval_to_deadline(2000,kMillisecondScale,&dl);
        while(__atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE) &&
              !__atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE)) {
            if(IOLockSleepDeadline(g.lock,const_cast<uint32_t *>(&gSuspendPaused),dl,THREAD_UNINT)==THREAD_TIMED_OUT)
                break;
        }
    }
    const bool stillPaused=__atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE)!=0u;
    const bool suspendFailed=__atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE)!=0u;
    if(stillPaused || suspendFailed) {
        /* Suspend did not resume within 2 s or failed fatally (Phase::Failed): do not touch GPU/SMMU
         * MMIO while power may be collapsed or GMU failed, but still release software references and
         * call terminate() so IOKit never leaks this user client. `free()` keeps core_ live when live_==true. */
        if(g.displayHold.releaseOwner(this))IOLockWakeup(g.lock,&g.displayHoldWait,false);
        AGXDeviceUserClient *mailbox=nullptr;
        if(gMailboxOwner==this) {
            mailbox=gMailboxOwner;
            __atomic_store_n(&gMailboxOwner,(AGXDeviceUserClient *)nullptr,__ATOMIC_RELEASE);
            IOLockWakeup(g.lock,&gMailboxWait,false);
        }
        IOLockUnlock(g.lock);
        if(mailbox)mailbox->release();
        IOLog("NativeAdreno: clientClose terminating without GPU MMIO teardown (paused=%u failed=%u)\n",
              stillPaused?1u:0u,suspendFailed?1u:0u);
        terminate();
        return kIOReturnSuccess;
    }
    waitRetireIdleLocked();
    if(g.displayHold.releaseOwner(this))IOLockWakeup(g.lock,&g.displayHoldWait,false);
    IOReturn status=kIOReturnSuccess;
    AGXDeviceUserClient *mailbox=nullptr;
    if(gMailboxOwner==this) {
        mailbox=gMailboxOwner;
        __atomic_store_n(&gMailboxOwner,(AGXDeviceUserClient *)nullptr,__ATOMIC_RELEASE);
        IOLockWakeup(g.lock,&gMailboxWait,false);
    }
    if(live_) {
        const uint64_t peak=core_->windowPeak();
        status=core_->releaseAll(&g.clock,2000000);
        /* The address space goes once the GPU no longer runs it: idle, and the kernel table back in the bank if it was installed. */
        if(!status && space_)status=g.submit->forgetVm(space_->vm(),&g.clock,2000000);
        if(!status && space_) {
            space_->vm()->setGlobalImportIndex(nullptr);
            status=g.context->destroyVm(space_);
            if(!status)space_=nullptr;
        }
        /* A failed teardown leaves the objects (and the address space) live: nothing is forced or reused. */
        if(!status) {
            __atomic_store_n(&live_,false,__ATOMIC_RELEASE);
            if(kernel_)g.kernel_client=false;
            if(scanoutProducer_) {
                scanoutProducer_=false;
                scanoutTask_=nullptr;
                if(g.scanout_clients>0)--g.scanout_clients;
                ++g.scanout_connection;
                g.scanout_latest_fence=0;
                resetScanoutClaimsLocked();
            }
            if(row_<4)g.rows[row_]=false;
            row_=4;
            ++g.closed;__atomic_fetch_add(&native_adreno_metal_diag.closes,1,__ATOMIC_RELAXED);
            if(NativeAdrenoClientRecord *record=clientRecord(name_)) {
                record->closes=record->closes+1;record->slot=0xff;
                if(peak>>20>record->peak_mib)record->peak_mib=uint32_t(peak>>20);
            }
        }
        if(g.submit && g.submit->poisoned())IOLockWakeup(g.lock,&g.displayHoldWait,false);
        refreshStatusPageLocked();
    }
    IOLockUnlock(g.lock);
    if(g.submit && g.submit->poisoned())native_adreno_fence_page_refresh();
    if(mailbox)mailbox->release();
    if(!status)terminate();
    return status;
}
void AGXDeviceUserClient::free()
{
    if(turnip_) {
        turnip_->teardown();
        delete turnip_;
        turnip_=nullptr;
        IOUserClient::free();
        return;
    }
    if(glSurfaceOnly_)releaseGlSurfaceState();
    dropViews(0);
    if(g.lock) {
        IOLockLock(g.lock);
        if(g.displayHold.releaseOwner(this))IOLockWakeup(g.lock,&g.displayHoldWait,false);
        IOLockUnlock(g.lock);
    }
    if(views_) {IODelete(views_,View,view_capacity_);views_=nullptr;view_capacity_=0;}
    /* Still live only when a teardown failed: its objects stay referenced by the VM and the ring, so the core is kept, not freed. */
    if(core_ && !live_) {delete core_;core_=nullptr;}
    IOUserClient::free();
}
IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory)
{
    if(memory)*memory=nullptr;
    if(!memory || !options)return kIOReturnBadArgument;
    if(turnip_)return kIOReturnUnsupported;
    if(glSurfaceOnly_)return kIOReturnUnsupported;
    if(__atomic_load_n(&closing_,__ATOMIC_ACQUIRE))return kIOReturnNotReady;
    IOReturn status=kIOReturnNotFound;
    if(type==NativeAdrenoScanoutType) {
        IOLockLock(g.lock);
        const bool ok=!closing_ && (live_ || handoffOnly_);
        IOLockUnlock(g.lock);
        if(!ok)return kIOReturnNotReady;
        IOMemoryDescriptor *scanout=native_gop_handoff_memory();
        if(!scanout)return kIOReturnNotReady;
        *memory=scanout;                        /* already retained for the caller */
        *options=kIOMapAnywhere|kIOMapInhibitCache;   /* firmware framebuffer: device memory, never cached by the CPU */
        return kIOReturnSuccess;
    }
    if(type==NativeAdrenoMailboxType) {
        IOLockLock(g.lock);
        if(!closing_ && live_ && gMailbox && gMailboxOwner==this) {
            if(!gPollerStarted) {
                thread_t thread=nullptr;
                if(kernel_thread_start(nativeAdrenoMailboxPoller,nullptr,&thread)==KERN_SUCCESS) {thread_deallocate(thread);gPollerStarted=true;}
            }
            IOLockWakeup(g.lock,&gMailboxWait,false);
            gMailbox->retain();
            *memory=gMailbox;
            *options=kIOMapAnywhere;   /* ordinary cached memory: both sides are CPUs, so it is coherent */
            __atomic_fetch_add(&native_adreno_metal_diag.mb_maps,1,__ATOMIC_RELAXED);
            IOLockUnlock(g.lock);
            return kIOReturnSuccess;
        }
        IOLockUnlock(g.lock);
        return kIOReturnNotReady;
    }
    if(type==NativeAdrenoFencePageType) {
        IOLockLock(g.lock);
        if(!closing_ && live_ && gFencePage) {
            gFencePage->retain();
            *memory=gFencePage;
            *options=kIOMapAnywhere|kIOMapReadOnly;
            IOLockUnlock(g.lock);
            return kIOReturnSuccess;
        }
        IOLockUnlock(g.lock);
        return kIOReturnNotReady;
    }
    if(type==NativeAdrenoStatusPageType) {
        IOLockLock(g.lock);
        if(!closing_ && live_ && gStatusPage) {
            gStatusPage->retain();
            *memory=gStatusPage;
            *options=kIOMapAnywhere|kIOMapReadOnly;
            IOLockUnlock(g.lock);
            return kIOReturnSuccess;
        }
        IOLockUnlock(g.lock);
        return kIOReturnNotReady;
    }
    __atomic_fetch_add(&native_adreno_view_diag[0],1,__ATOMIC_RELAXED);
    /* [5]: threads inside this function right now (a thread stuck here, on the gate or in a mapping, shows as a non-zero count that stays). */
    struct Inside {Inside() {__atomic_fetch_add(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);} ~Inside() {__atomic_fetch_sub(&native_adreno_view_diag[5],1,__ATOMIC_RELAXED);}} inside;
    IOLockLock(g.lock);
    if(closing_) {IOLockUnlock(g.lock);return kIOReturnNotReady;}
    if(!growViews(type)) {IOLockUnlock(g.lock);return kIOReturnNoMemory;}
    while(View *w=viewSlot(type)) {
        if(!w->dropping)break;
        IOLockSleep(g.lock,&g.viewDropWait,THREAD_UNINT);
    }
    if(closing_) {IOLockUnlock(g.lock);return kIOReturnNotReady;}
    View *v=viewSlot(type);
    if(v && v->descriptor && v->token==type) {
        v->descriptor->retain();*memory=v->descriptor;*options=v->options?v->options:(kIOMapAnywhere|kIOMapInhibitCache);
        __atomic_fetch_add(&native_adreno_view_diag[2],1,__ATOMIC_RELAXED);
        IOLockUnlock(g.lock);
        return kIOReturnSuccess;
    }
    NativeAdrenoMemory *backing=live_?core_->memoryForToken(type):nullptr;
    if(backing && backing->system() && backing->descriptor() && v && !v->descriptor) {
        /* System memory: the view maps the BO's own descriptor, its VM object, as Metal's resources are mapped into their process.
         * Pass the matching cache mode (write-combined unless owned-coherent) so client views never silently map WC BOs cacheable. */
        IOMemoryDescriptor *descriptor=backing->descriptor();
        const IOOptionBits opt=kIOMapAnywhere|(backing->writeCombined()?kIOMapWriteCombineCache:kIOMapDefaultCache);
        descriptor->retain();v->token=type;v->options=opt;v->descriptor=descriptor;
        descriptor->retain();*memory=descriptor;
        *options=opt;
        __atomic_fetch_add(&native_adreno_view_diag[1],1,__ATOMIC_RELAXED);
        status=kIOReturnSuccess;
    }
    else if(backing) {
        /* The BO's pages are cached in the kernel and the GPU's PTEs are non-cacheable, so the client needs an uncached
         * view. A mapping of the buffer descriptor with a different cache mode is not reliable, so describe the same raw
         * physical spans (the ones the SMMU maps) and ask for kIOMapInhibitCache, exactly how the board code maps the
         * ring and the GMU windows. The descriptor does not retain the pages: the client must unmap before BoCpuUnmap/BoFree. */
        /* A BO's pages can come scattered, one span per page (a 64 MiB BO is 16384 of them): the descriptor takes them all. A fixed 64-entry
         * array made every scattered BO above 256 KiB fail to map (VK_ERROR_MEMORY_MAP_FAILED, int-084), only when memory happened to be
         * fragmented. The descriptor copies the ranges. */
        const size_t count=backing->spanCount();
        if(!count)status=kIOReturnNoResources;
        else {
            IOAddressRange *ranges=IONewData(IOAddressRange,count);
            if(!ranges)status=kIOReturnNoMemory;
            else {
                for(size_t i=0;i<count;++i)ranges[i]={backing->spans()[i].physical,backing->spans()[i].bytes};
                IOMemoryDescriptor *descriptor=IOMemoryDescriptor::withAddressRanges(ranges,(UInt32)count,
                    static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryTypePhysical64),nullptr);
                IODeleteData(ranges,IOAddressRange,count);
                if(!descriptor)status=kIOReturnNoMemory;
                else {
                    bool cached=false;
                    if(v && !v->descriptor) {v->token=type;v->options=kIOMapAnywhere|kIOMapInhibitCache;v->descriptor=descriptor;descriptor->retain();cached=true;}
                    if(!cached) {
                        /* Never hand out a view that cannot be torn down again. */
                        descriptor->release();
                        status=kIOReturnNoResources;
                    } else {
                        *memory=descriptor;
                        *options=kIOMapAnywhere|kIOMapInhibitCache;
                        __atomic_fetch_add(&native_adreno_view_diag[1],1,__ATOMIC_RELAXED);
                        status=kIOReturnSuccess;
                    }
                }
            }
        }
    }
    IOLockUnlock(g.lock);
    if(status){__atomic_fetch_add(&native_adreno_view_diag[3],1,__ATOMIC_RELAXED);native_adreno_view_diag[4]=(uint32_t)status;}
    return status;
}
/* Fence waits as the callers see them (int-147; method 6's own statistics count every poll): [0] waits, [1] us waited in total, [2] pauses
 * taken outside the connection lock, [3] the longest wait in us, [4] polls answered without the lock. */
extern "C" {volatile uint64_t native_adreno_wait_outer[5];}
static void lockTimed(uint64_t *clock)
{
    if(!clock) {IOLockLock(g.lock);return;}
    if(!IOLockTryLock(g.lock)) {
        const uint64_t began=mach_absolute_time();
        IOLockLock(g.lock);
        clock[LockWaited]+=mach_absolute_time()-began;
    }
    clock[LockSince]=mach_absolute_time();
}
static void unlockTimed(uint64_t *clock)
{
    const uint64_t now=mach_absolute_time();
    IOLockUnlock(g.lock);
    if(clock)clock[LockHeld]+=now-clock[LockSince];
}
static uint32_t microseconds(uint64_t from,uint64_t to)
{
    uint64_t ns=0;
    if(to>from)absolutetime_to_nanoseconds(to-from,&ns);
    return uint32_t(ns/1000>UINT32_MAX?UINT32_MAX:ns/1000);
}
/* Whether the CP has not reached fence yet on the ring that issued it (NativeAdrenoSubmit::fencePending),
 * read when the lock is free. The display's global-min prefix (native_adreno_fences) stays below a finished
 * Ring 0 fence whenever an older Ring 1 fence is still pending; checking per-ring avoids false sleep-to-deadline. */
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired);
static bool fencePending(uint64_t fence)
{
    if(!fence || fence>UINT32_MAX || !g.submit || !g.lock || !IOLockTryLock(g.lock))return false;
    const bool pending=g.submit->fencePending(uint32_t(fence));
    IOLockUnlock(g.lock);
    return pending;
}
static inline bool isSubmitMethod(uint32_t method)
{
    return native_adreno_suspend_gate::isSubmitMethod(method);
}
static inline bool isSuspendBlocked()
{
    return __atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE);
}
static inline native_adreno_suspend_gate::Action suspendGateAction(bool allowWait)
{
    return native_adreno_suspend_gate::decide(
        __atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE)!=0u,
        __atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE)!=0u,
        allowWait);
}
/* Called with g.lock held. Returns true iff the caller may proceed (neither paused nor failed). */
static bool waitSuspendGateLocked(bool allowWait)
{
    auto action=suspendGateAction(allowWait);
    if(action==native_adreno_suspend_gate::Action::Wait) {
        uint64_t dl=0;
        clock_interval_to_deadline(native_adreno_suspend_gate::kResumeWaitBudgetMs,kMillisecondScale,&dl);
        do {
            if(IOLockSleepDeadline(g.lock,const_cast<uint32_t *>(&gSuspendPaused),dl,THREAD_UNINT)==THREAD_TIMED_OUT)
                break;
            action=suspendGateAction(allowWait);
        } while(action==native_adreno_suspend_gate::Action::Wait);
        action=suspendGateAction(allowWait);
    }
    return action==native_adreno_suspend_gate::Action::Proceed;
}
/* Unlocked fast path for WaitFence entry. */
static bool waitSuspendGate(bool allowWait)
{
    const auto action=suspendGateAction(allowWait);
    if(action==native_adreno_suspend_gate::Action::Proceed)return true;
    if(action==native_adreno_suspend_gate::Action::FailNotReady || !g.lock)return false;
    IOLockLock(g.lock);
    const bool ok=waitSuspendGateLocked(allowWait);
    IOLockUnlock(g.lock);
    return ok;
}
static inline bool isSuspendBlockedMethod(uint32_t method)
{
    return native_adreno_suspend_gate::isSuspendBlockedMethod(method);
}
static_assert(uint32_t(kIOReturnAborted) == uint32_t(NativeAdrenoScanoutCancelStatus),
              "NativeAdrenoScanoutCancelStatus must match kIOReturnAborted");
struct ScanoutTimeoutLog {
    bool valid = false;
    bool cancelled = false;
    uint32_t method = 0u;
    uint64_t key = 0u;
    uint32_t elapsed_us = 0u;
    uint32_t saw_wake = 0u;
    uint32_t wake_state = 0u;
    uint32_t wake_gen = 0u;
    uint32_t count = 0u;
};
static void recordScanoutTimeout(volatile uint32_t *stats,uint32_t method,uint64_t key,uint64_t startAbs,
    uint64_t nowAbs,bool sawWake,bool cancelled,const NativeAdrenoDisplayWakeInfo &info,ScanoutTimeoutLog *out)
{
    const uint32_t elapsed=microseconds(startAbs,nowAbs);
    uint32_t prev=__atomic_load_n(stats+3,__ATOMIC_RELAXED);
    while(elapsed>prev && !__atomic_compare_exchange_n(stats+3,&prev,elapsed,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    const uint32_t timeouts=__atomic_add_fetch(stats+2,1u,__ATOMIC_RELAXED);
    if(out && (timeouts<=8u || (timeouts&(timeouts-1u))==0u)) {
        out->valid=true;
        out->cancelled=cancelled;
        out->method=method;
        out->key=key;
        out->elapsed_us=elapsed;
        out->saw_wake=sawWake?1u:0u;
        out->wake_state=info.state;
        out->wake_gen=info.gen;
        out->count=timeouts;
    }
}
static NativeAdrenoDisplayWakeInfo sampleDisplayWakeInfo()
{
    NativeAdrenoDisplayWakeInfo info{};
    const bool ok=native_adreno_display_wake_info(&info);
    if(!ok && info.state==NATIVE_ADRENO_DISP_WAKE_CONTENDED)return info;
    if(!ok) {
        info.done_abs=0u;
        info.gen=0u;
        info.state=NATIVE_ADRENO_DISP_WAKE_NONE;
    }
    return info;
}
/* g.wake_lock is allocated once at publish and never destroyed for the driver's lifetime. */
static IOReturn dispatchWithScanoutWait(native_adreno_scanout::ScanoutWaitState &waitState,
    bool allowSuspendWait,const bool &live,NativeAdrenoUserClient *const &client,uint32_t method,
    const void *input,size_t inputSize,void *output,size_t outputSize,uint64_t *lockWait,ScanoutTimeoutLog *timeoutLog,
    NativeAdrenoRing **deferredWptrRingOut=nullptr)
{
    for(;;) {
        if(deferredWptrRingOut)*deferredWptrRingOut=nullptr;
        if(!live || !client)return kIOReturnNotReady;
        if(isSuspendBlockedMethod(method) && isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait))
            return kIOReturnNotReady;
        if(!live || !client)return kIOReturnNotReady;
        /* Arm/clear PR #1076 off-lock WPTR defer strictly around the inner locked client->dispatch()
         * call with zero lock drops in between, so concurrent submitters and non-runCore callers
         * (e.g. hangcheck/recover replay) never observe a stale defer_wptr_on_drop_ flag. */
        const bool armWptrDefer=deferredWptrRingOut!=nullptr && isSubmitMethod(method) && (g.submit || g.ring);
        if(armWptrDefer) {
            if(g.submit)g.submit->setDeferWptrOnDrop(true);
            else g.ring->setDeferWptrOnDrop(true);
        }
        const IOReturn rc=client->dispatch(method,input,inputSize,output,outputSize,&g.clock);
        if(armWptrDefer) {
            NativeAdrenoRing *deferred=nullptr;
            if(!rc) {
                if(g.submit)deferred=g.submit->takeDeferredWptrRing();
                else if(g.ring->wptrDeferred()) {g.ring->clearWptrDeferred();deferred=g.ring;}
            }
            if(g.submit)g.submit->setDeferWptrOnDrop(false);
            else g.ring->setDeferWptrOnDrop(false);
            *deferredWptrRingOut=deferred;
        }
        if(rc!=kIOReturnBusy ||
           (method!=NativeAdrenoMethodSubmitManifest && method!=NativeAdrenoMethodSubmitManifestFlex)) {
            if(waitState.initialized)
                __atomic_fetch_add(native_adreno_scanout_waits+1,1u,__ATOMIC_RELAXED);
            return rc;
        }
        const uint64_t key=client->blockedScanoutSurface();
        if(!key || !g.wake_lock)return rc;
        volatile uint32_t *stats=native_adreno_scanout_waits;
        const uint64_t now=mach_absolute_time();
        NativeAdrenoDisplayWakeInfo wakeInfo=sampleDisplayWakeInfo();
        if(!waitState.initialized) {
            uint64_t baseAbs=0,graceAbs=0,maxAbs=0;
            nanoseconds_to_absolutetime(250ull*NSEC_PER_MSEC,&baseAbs);
            nanoseconds_to_absolutetime(250ull*NSEC_PER_MSEC,&graceAbs);
            nanoseconds_to_absolutetime(1500ull*NSEC_PER_MSEC,&maxAbs);
            waitState.init(now,wakeInfo,baseAbs,graceAbs,maxAbs,baseAbs);
            __atomic_fetch_add(stats,1u,__ATOMIC_RELAXED);
        }
        bool sawWake=false;
        const uint64_t deadline=waitState.nextDeadlineAbs(now,wakeInfo,&sawWake);
        if(!deadline) {
            const bool cancelled=waitState.displayCancelled();
            recordScanoutTimeout(stats,method,key,waitState.startAbs,now,sawWake,cancelled,wakeInfo,timeoutLog);
            /* Pre-submit rejection only (client->dispatch() returned kIOReturnBusy; zero new GPU fence issued). */
            return cancelled?kIOReturnAborted:kIOReturnTimeout;
        }
        /* Reacquire g.lock after every single bounded slice (<=250 ms) so live/client invalidation is checked. */
        unlockTimed(lockWait);
        __atomic_fetch_add(stats+4,1u,__ATOMIC_SEQ_CST);
        IOLockLock(g.wake_lock);
        while(native_adreno_scanout_busy(key)) {
            if(mach_absolute_time()>=deadline)break;
            if(IOLockSleepDeadline(g.wake_lock,const_cast<uint32_t *>(stats+4),deadline,THREAD_UNINT)!=THREAD_AWAKENED)
                break;
        }
        const bool busy=native_adreno_scanout_busy(key);
        IOLockUnlock(g.wake_lock);
        __atomic_fetch_sub(stats+4,1u,__ATOMIC_SEQ_CST);
        lockTimed(lockWait);
        const uint64_t after=mach_absolute_time();
        const uint32_t elapsed=microseconds(waitState.startAbs,after);
        uint32_t prev=__atomic_load_n(stats+3,__ATOMIC_RELAXED);
        while(elapsed>prev && !__atomic_compare_exchange_n(stats+3,&prev,elapsed,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
        if(!live || !client)return kIOReturnNotReady;
        if(!busy)continue;
        wakeInfo=sampleDisplayWakeInfo();
        if(!waitState.nextDeadlineAbs(after,wakeInfo,&sawWake)) {
            /* Re-sample busy and client liveness after g.lock reacquisition so a concurrent release retries. */
            if(!live || !client)return kIOReturnNotReady;
            if(!native_adreno_scanout_busy(key))continue;
            const bool cancelled=waitState.displayCancelled();
            recordScanoutTimeout(stats,method,key,waitState.startAbs,after,sawWake,cancelled,wakeInfo,timeoutLog);
            return cancelled?kIOReturnAborted:kIOReturnTimeout;
        }
    }
}
static IOReturn runCore(AGXDeviceUserClient *connection,uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait,bool fromMailbox)
{
    const bool allowSuspendWait=!fromMailbox;
    if(method==NativeAdrenoMethodSetMetadata && input && input_size==sizeof(NativeAdrenoAbiMetadata)) {
        const NativeAdrenoAbiMetadata *meta=static_cast<const NativeAdrenoAbiMetadata *>(input);
        const bool isUbwcMeta=meta->bytes>=4 &&
            (!memcmp(meta->text,"DPUQ",4) || !memcmp(meta->text,"UBWC",4) || !memcmp(meta->text,"UBWI",4) ||
             !memcmp(meta->text,"UBW0",4) || !memcmp(meta->text,"UBW4",4) || !memcmp(meta->text,"UBWP",4) ||
             !memcmp(meta->text,"UBWR",4) || !memcmp(meta->text,"UBWQ",4));
        if(!isUbwcMeta) {
            /* The raw test's line and the Turnip phase's line ("T ..." result or "W ..." watchdog sample) are kept apart, so neither hides the other. */
            const bool turnip=meta->bytes>=2 && (meta->text[0]=='T' || meta->text[0]=='W') && meta->text[1]==' ';
            char *line=turnip?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
            uint32_t n=meta->bytes<sizeof(native_adreno_metal_diag.report)-1?meta->bytes:uint32_t(sizeof(native_adreno_metal_diag.report)-1);
            memset(line,0,sizeof(native_adreno_metal_diag.report));
            memcpy(line,meta->text,n);
            __atomic_fetch_add(&native_adreno_metal_diag.reports,1,__ATOMIC_RELAXED);
        }
    }
    /* A call that is still running when the boot page is photographed shows as inflight = its method number + 1 (0 = none), so a hang in the
     * kernel is attributable to one ABI method. */
    native_adreno_metal_diag.inflight=method+1;
    native_adreno_metal_diag.inflight_since_calls=__atomic_load_n(&native_adreno_metal_diag.calls,__ATOMIC_RELAXED);
    IOReturn status;
    if(method==NativeAdrenoMethodWaitFence && !waitSuspendGate(allowSuspendWait))
        return kIOReturnNotReady;
    if(method==NativeAdrenoMethodWaitFence && __atomic_load_n(&connection->live_,__ATOMIC_ACQUIRE) && input && input_size==sizeof(NativeAdrenoAbiWaitFence) && g.clock.now_us) {
        /* int-147: a fence wait pauses outside the lock. int-146 slept inside the lock (up to the caller's 1 ms slice per call), so every
         * other thread's submit, map or allocation waited for the GPU to finish unrelated work. i55eb173a6: the polls still took the lock
         * every 100 us or less, and with several processes waiting (the render server, the poster extension) a poll waited up to 46 ms for
         * it. While the CP has not reached the fence the poll now reads the ring's fence word without the lock; the core's own zero-timeout
         * wait (retirement, statistics, the stall handler) runs under the lock once the fence has passed and when the time is up. The pause
         * is the board's (until the next GPU interrupt, at most 100 us). */
        NativeAdrenoAbiWaitFence poll{};
        memcpy(&poll,input,sizeof(poll));
        const uint64_t timeout_us=poll.timeout_ns==0?0:(poll.timeout_ns<1000u?1u:poll.timeout_ns/1000u),began=g.clock.now_us(g.clock.cookie);
        poll.timeout_ns=0;
        uint64_t waited=0,lastStallPollUs=0;
        uint32_t pauses=0;
        status=kIOReturnTimeout;
        FenceWaiter self{uint32_t(poll.fence),false,nullptr,nullptr};
        const bool wake=timeout_us && __atomic_load_n(&g.interrupts,__ATOMIC_ACQUIRE) &&
            __atomic_load_n(&g.retireWorkerArmed,__ATOMIC_ACQUIRE) && g.wake_by_interrupt && g.wake_lock;
        bool slept=false;
        if(wake) {
            IOLockLock(g.wake_lock);
            self.next=g.waiters;if(g.waiters)g.waiters->prev=&self;g.waiters=&self;
            IOLockUnlock(g.wake_lock);
        }
        for(;;) {
            waited=g.clock.now_us(g.clock.cookie)-began;
            bool polled=false;
            if(wake) {
                IOLockLock(g.wake_lock);
                self.armed=true;
                IOLockUnlock(g.wake_lock);
            }
            /* Sample the IRQ sequence BEFORE checking the fence so a GPU interrupt arriving between fencePending()
             * and assert_wait_timeout() wakes immediately instead of sleeping a full gPauseUs slice. */
            const uint32_t irqSeq=g.irq_seq?__atomic_load_n(g.irq_seq,__ATOMIC_ACQUIRE):0;
            if(waited>=timeout_us || isSuspendBlocked() || !fencePending(poll.fence) || (waited>=lastStallPollUs+50000ull)) {
                /* The connection's own core while it is live; a close that ran between two polls ends the wait. */
                lockTimed(lockWait);
                if(isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait)) {
                    status=kIOReturnNotReady;
                    unlockTimed(lockWait);
                    break;
                }
                bool retiring_timeout=false;
                if(g.retire_in_flight && g.submit && g.submit->hasRetiringFenceAtOrBefore(uint32_t(poll.fence))) {
                    const uint64_t elapsed=g.clock.now_us(g.clock.cookie)-began;
                    if(!timeout_us || elapsed>=timeout_us) {
                        retiring_timeout=true;
                    } else {
                        const uint64_t left=timeout_us-elapsed;
                        uint64_t dl=0;
                        clock_interval_to_deadline(left>UINT32_MAX?UINT32_MAX:uint32_t(left),NSEC_PER_USEC,&dl);
                        (void)waitRetireIdleLockedDeadline(dl);
                        if(isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait)) {
                            status=kIOReturnNotReady;
                            unlockTimed(lockWait);
                            break;
                        }
                        if(g.retire_in_flight && g.submit && g.submit->hasRetiringFenceAtOrBefore(uint32_t(poll.fence)))
                            retiring_timeout=true;
                    }
                }
                status=retiring_timeout?kIOReturnTimeout:(connection->live_?connection->core_->dispatch(method,&poll,sizeof(poll),output,output_size,&g.clock):kIOReturnNotReady);
                if(status==kIOReturnBusy)status=kIOReturnTimeout;
                refreshStatusPageLocked();
                unlockTimed(lockWait);
                polled=true;
                waited=g.clock.now_us(g.clock.cookie)-began;
                lastStallPollUs=waited;
                if(status!=kIOReturnTimeout || waited>=timeout_us)break;
            } else native_adreno_wait_outer[4]=native_adreno_wait_outer[4]+1;
            native_adreno_wait_outer[2]=native_adreno_wait_outer[2]+1;
            ++pauses;
            if(wake) {
                const uint64_t left=timeout_us>waited?(timeout_us-waited):1ull;
                const uint64_t slice=left>50000ull?50000ull:left;
                uint64_t deadline=0;
                clock_interval_to_deadline(slice>UINT32_MAX?UINT32_MAX:uint32_t(slice),NSEC_PER_USEC,&deadline);
                IOLockLock(g.wake_lock);
                if(self.armed && !isSuspendBlocked()) {
                    slept=true;
                    if(IOLockSleepDeadline(g.wake_lock,&self,deadline,THREAD_UNINT)==THREAD_TIMED_OUT &&
                       slice==left)
                        native_adreno_fence_wake[5]=native_adreno_fence_wake[5]+1;
                }
                IOLockUnlock(g.wake_lock);
                continue;
            }
            const int idleStatus=g.wait_irq?g.wait_irq(irqSeq):(g.clock.idle?g.clock.idle(g.clock.cookie):1);
            if(idleStatus) {
                if(!polled) {
                    lockTimed(lockWait);
                    if(isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait)) {
                        status=kIOReturnNotReady;
                        unlockTimed(lockWait);
                        break;
                    }
                    bool retiring_timeout=false;
                    if(g.retire_in_flight && g.submit && g.submit->hasRetiringFenceAtOrBefore(uint32_t(poll.fence))) {
                        const uint64_t elapsed=g.clock.now_us(g.clock.cookie)-began;
                        if(!timeout_us || elapsed>=timeout_us) {
                            retiring_timeout=true;
                        } else {
                            const uint64_t left=timeout_us-elapsed;
                            uint64_t dl=0;
                            clock_interval_to_deadline(left>UINT32_MAX?UINT32_MAX:uint32_t(left),NSEC_PER_USEC,&dl);
                            (void)waitRetireIdleLockedDeadline(dl);
                            if(isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait)) {
                                status=kIOReturnNotReady;
                                unlockTimed(lockWait);
                                break;
                            }
                            if(g.retire_in_flight && g.submit && g.submit->hasRetiringFenceAtOrBefore(uint32_t(poll.fence)))
                                retiring_timeout=true;
                        }
                    }
                    status=retiring_timeout?kIOReturnTimeout:(connection->live_?connection->core_->dispatch(method,&poll,sizeof(poll),output,output_size,&g.clock):kIOReturnNotReady);
                    if(status==kIOReturnBusy)status=kIOReturnTimeout;
                    refreshStatusPageLocked();
                    unlockTimed(lockWait);
                    waited=g.clock.now_us(g.clock.cookie)-began;
                }
                break;
            }
        }
        if(wake) {
            IOLockLock(g.wake_lock);
            if(self.prev)self.prev->next=self.next;else g.waiters=self.next;
            if(self.next)self.next->prev=self.prev;
            IOLockUnlock(g.wake_lock);
            if(slept)native_adreno_fence_wake[4]=native_adreno_fence_wake[4]+1;
        }
        native_adreno_wait_outer[0]=native_adreno_wait_outer[0]+1;native_adreno_wait_outer[1]=native_adreno_wait_outer[1]+waited;
        if(waited>native_adreno_wait_outer[3])native_adreno_wait_outer[3]=waited;
        if(g.reportInterval && connection->isCompositor_) {
            __atomic_fetch_add(&g.wsWaitCount,1ull,__ATOMIC_RELAXED);
            __atomic_fetch_add(&g.wsWaitUsSum,waited,__ATOMIC_RELAXED);
            atomicMaxU64(&g.wsWaitUsMax,waited);
            if(pauses==0)__atomic_fetch_add(&g.wsWaitFast,1ull,__ATOMIC_RELAXED);
        }
    } else {
        /* A BoAlloc's system pages are made and wired before the lock is taken (NativeAdrenoMemory::prepareSystem): i14aef633e spent 4.0 s
         * in 5454 allocations under it, while every other process's submit, map and wait poll queued behind. The lock is held briefly
         * first for the client's limits; pages the call does not take are given back after it. */
        NativeAdrenoSystemPages pages{};
        const bool alloc=method==NativeAdrenoMethodBoAlloc && input && input_size==sizeof(NativeAdrenoAbiBoAlloc);
        NativeAdrenoAbiBoAlloc request{};
        uint64_t began=0,limited=0,made=0,wired=0,prepared=0,locked=0,dispatched=0;
        uint32_t spans=0;
        bool offered=false,cleaned=false;
        if(alloc) {
            memcpy(&request,input,sizeof(request));
            began=mach_absolute_time();
            lockTimed(lockWait);
            const uint64_t limit=connection->live_?connection->core_->boLimit():0;
            unlockTimed(lockWait);
            limited=mach_absolute_time();
            if(!request.contiguous && request.bytes && !(request.bytes&4095) && request.bytes<=limit)
                (void)NativeAdrenoMemory::prepareSystem((size_t)request.bytes,NativeAdrenoUserClient::systemWriteCombined(),&pages);
            offered=pages.descriptor!=nullptr;made=pages.made;wired=pages.wired;cleaned=pages.cleaned;
            prepared=mach_absolute_time();
        }
        /* i e38a0b1eb: a BoFree held the lock up to 38 ms, unwiring and freeing a large BO's pages; they now go after the lock. */
        NativeAdrenoSystemPages freed{};
        NativeAdrenoImportedPages freedImp{};
        const bool freeing=method==NativeAdrenoMethodBoFree;
        const bool isWs=g.reportInterval && connection->isCompositor_;
        const bool measure=isWs && isSubmitMethod(method);
        const bool segMeasure=(g.reportInterval || MUYU_GPU_TRACE_ON()) && connection->isCompositor_ && isSubmitMethod(method);
        const bool measureMem=isWs && !alloc && method==NativeAdrenoMethodBoMap;
        const uint64_t beforeLock=(measure || segMeasure || measureMem)?mach_absolute_time():0;
        lockTimed(lockWait);
        locked=mach_absolute_time();
        spans=native_adreno_bo_memory[1];
        ScanoutTimeoutLog timeoutLog{};
        NativeAdrenoSubmitSegs submitSeg{};
        if(isSuspendBlockedMethod(method) && isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait)) {
            status=kIOReturnNotReady;
        } else {
            if(connection->live_)connection->core_->offerSystemPages(pages.descriptor?&pages:nullptr);
            if(connection->live_ && freeing) {
                connection->core_->collectFreedPages(&freed);
                connection->core_->collectFreedImportedPages(&freedImp);
            }
            if(segMeasure && g.submit)g.submit->setTimingEnabled(true,mach_absolute_time);
            NativeAdrenoRing *deferredWptrRing=nullptr;
            const bool retry_retire_busy=(freeing || isSubmitMethod(method) || method==NativeAdrenoMethodCloseQueue);
            status=native_adreno_scanout::dispatchWithRetireRetry(
                [&](native_adreno_scanout::ScanoutWaitState &waitState) {
                    return dispatchWithScanoutWait(waitState,allowSuspendWait,connection->live_,connection->core_,method,
                        input,input_size,output,output_size,lockWait,&timeoutLog,&deferredWptrRing);
                },
                [&](IOReturn rc) {
                    if(!retry_retire_busy || rc!=kIOReturnBusy || !g.retire_in_flight || !connection->live_)return false;
                    if(isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait))return false;
                    if(!connection->live_)return false;
                    if(freeing) {
                        connection->core_->collectFreedPages(nullptr);
                        connection->core_->collectFreedImportedPages(nullptr);
                    }
                    waitRetireIdleLocked();
                    if(isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait))return false;
                    if(freeing && connection->live_) {
                        connection->core_->collectFreedPages(&freed);
                        connection->core_->collectFreedImportedPages(&freedImp);
                    }
                    return connection->live_;
                });
            if(segMeasure && g.submit) {
                submitSeg=g.submit->lastSubmitSegs();
                g.submit->setTimingEnabled(false,nullptr);
            }
            if(!status && deferredWptrRing) {
                /* onepluspad-2pro-macos PR #1076: first CP_RB_WPTR write was dropped by GMU AHB fence while GX
                 * wakes from IFPC (~140-200 us). Release g.lock, sleep once off-lock, then flush WPTR cleanly. */
                if(connection->live_)connection->core_->offerSystemPages(nullptr);
                unlockTimed(lockWait);
                uint32_t wptrWakeDummy=0;
                if(assert_wait_timeout(event_t(&wptrWakeDummy),THREAD_UNINT,140u,NSEC_PER_USEC)==THREAD_WAITING)
                    (void)thread_block(THREAD_CONTINUE_NULL);
                lockTimed(lockWait);
                if(!isSuspendBlocked() && !deferredWptrRing->poisoned() &&
                   deferredWptrRing->current() && deferredWptrRing->restorePending())
                    (void)deferredWptrRing->restoreWptr();
            }
            if(method==NativeAdrenoMethodWaitFence && status==kIOReturnBusy && g.retire_in_flight && connection->live_) {
                NativeAdrenoAbiWaitFence wf{};
                if(input && input_size==sizeof(wf))memcpy(&wf,input,sizeof(wf));
                const uint64_t wf_us=wf.timeout_ns/1000;
                if(!wf_us) {
                    status=kIOReturnTimeout;
                } else {
                    uint64_t dl=0;
                    clock_interval_to_deadline(wf_us>UINT32_MAX?UINT32_MAX:uint32_t(wf_us),NSEC_PER_USEC,&dl);
                    (void)waitRetireIdleLockedDeadline(dl);
                    if(!connection->live_ || (isSuspendBlocked() && !waitSuspendGateLocked(allowSuspendWait)) || !connection->live_)status=kIOReturnNotReady;
                    else if(g.retire_in_flight && g.submit && g.submit->hasRetiringFenceAtOrBefore(uint32_t(wf.fence)))status=kIOReturnTimeout;
                    else status=connection->core_->dispatch(method,input,input_size,output,output_size,&g.clock);
                    if(status==kIOReturnBusy)status=kIOReturnTimeout;
                }
            }
        }
        if(isSubmitMethod(method) && !status && output && output_size==sizeof(NativeAdrenoAbiSubmitReply)) {
            NativeAdrenoAbiSubmitReply submitReply{};
            memcpy(&submitReply,output,sizeof(submitReply));
            if(submitReply.fence) {
                const uint32_t fence32=uint32_t(submitReply.fence);
                const uint32_t ringIdx=g.submit?g.submit->ringIndexForFence(fence32):0u;
                g.displayHold.noteSubmit(proc_selfpid(),ringIdx,submitReply.fence);
                if(connection->isCompositor_)__atomic_store_n(&g.wsLastFence,fence32,__ATOMIC_RELEASE);
                if(connection->scanoutProducer_ && g.scanout_clients==1u) {
                    const NativeAdrenoStatusCounts sc=g.status.counts();
                    g.scanout_latest_fence=fence32;
                    gScanoutSubmits[fence32&127u]={sc.faults,sc.suspends,fence32,ringIdx,g.scanout_connection};
                }
            }
        }
        if(connection->live_)connection->core_->offerSystemPages(nullptr);
        if(connection->live_ && freeing) {
            connection->core_->collectFreedPages(nullptr);
            connection->core_->collectFreedImportedPages(nullptr);
        }
        if(method==NativeAdrenoMethodBoMap && !status && connection->live_ && !connection->kernel_)
            if(NativeAdrenoClientRecord *record=clientRecord(connection->name_))
                if(connection->core_->windowPeak()>>20>record->peak_mib)record->peak_mib=uint32_t(connection->core_->windowPeak()>>20);
        if(g.submit && g.submit->poisoned())IOLockWakeup(g.lock,&g.displayHoldWait,false);
        const uint64_t beforeTail=segMeasure?mach_absolute_time():0;
        if(isSubmitMethod(method) || method==NativeAdrenoMethodWaitFence ||
           method==NativeAdrenoMethodBoFree || method==NativeAdrenoMethodGetStatus)
            refreshStatusPageLocked();
        const uint64_t tailTicks=segMeasure?(mach_absolute_time()-beforeTail):0;
        spans=native_adreno_bo_memory[1]-spans;
        dispatched=mach_absolute_time();
        if(isWs) {
            auto &t=g.compositor;
            if(method==NativeAdrenoMethodBoAlloc)++t.boAlloc;
            else if(method==NativeAdrenoMethodBoMap)++t.boMap;
            else if(method==NativeAdrenoMethodBoFree)++t.boFree;
            else if(method==NativeAdrenoMethodGetStatus)++t.getStatus;
        }
        SubmitTiming report{};
        SubmitSegTiming segReport{};
        uint64_t rWaitCount=0,rWaitUsSum=0,rWaitUsMax=0,rWaitFast=0;
        uint64_t rBoImp=0,rMemCount=0,rMemUsSum=0,rMemUsMax=0;
        if(isSubmitMethod(method) && connection->isCompositor_ && !status)
            __atomic_fetch_add(&g.wsSubmitTotal,1ull,__ATOMIC_RELAXED);
        if(segMeasure && !status && g.segReportInterval) {
            auto &s=g.submitSegs;
            if(!s.start)s.start=locked;
            const uint64_t wl=locked-beforeLock;
            ++s.count;
            if(submitSeg.retire_acq_sync)++s.acqSync;
            s.waitLock+=wl;if(wl>s.maxWaitLock)s.maxWaitLock=wl;
            s.retireSync+=submitSeg.retire_sync;if(submitSeg.retire_sync>s.maxRetireSync)s.maxRetireSync=submitSeg.retire_sync;
            s.publish+=submitSeg.publish_manifest;if(submitSeg.publish_manifest>s.maxPublish)s.maxPublish=submitSeg.publish_manifest;
            s.framed+=submitSeg.submit_framed;if(submitSeg.submit_framed>s.maxFramed)s.maxFramed=submitSeg.submit_framed;
            s.tail+=tailTicks;if(tailTicks>s.maxTail)s.maxTail=tailTicks;
            if(dispatched-s.start>=g.segReportInterval) {
                segReport=s;
                s={};
            }
        }
        if(measure && !status) {
            auto &t=g.compositor;
            if(!t.start)t.start=locked;
            const uint64_t wait=locked-beforeLock,work=dispatched-locked;
            ++t.count;t.wait+=wait;t.dispatch+=work;
            if(wait>t.maxWait)t.maxWait=wait;
            if(work>t.maxDispatch)t.maxDispatch=work;
            if(t.lastSubmit && locked>t.lastSubmit) {
                const uint64_t gap=locked-t.lastSubmit;
                t.gapSum+=gap;
                if(gap>t.gapMax)t.gapMax=gap;
            }
            t.lastSubmit=locked;
            if(dispatched-t.start>=g.reportInterval) {
                report=t;
                const uint64_t prevLast=t.lastSubmit;
                t={};
                t.lastSubmit=prevLast;
                rWaitCount=__atomic_exchange_n(&g.wsWaitCount,0ull,__ATOMIC_RELAXED);
                rWaitUsSum=__atomic_exchange_n(&g.wsWaitUsSum,0ull,__ATOMIC_RELAXED);
                rWaitUsMax=__atomic_exchange_n(&g.wsWaitUsMax,0ull,__ATOMIC_RELAXED);
                rWaitFast=__atomic_exchange_n(&g.wsWaitFast,0ull,__ATOMIC_RELAXED);
                rBoImp=__atomic_exchange_n(&g.wsBoImport,0ull,__ATOMIC_RELAXED);
                rMemCount=__atomic_exchange_n(&g.wsMemCount,0ull,__ATOMIC_RELAXED);
                rMemUsSum=__atomic_exchange_n(&g.wsMemUsSum,0ull,__ATOMIC_RELAXED);
                rMemUsMax=__atomic_exchange_n(&g.wsMemUsMax,0ull,__ATOMIC_RELAXED);
            }
        }
        unlockTimed(lockWait);
        if(timeoutLog.valid)
            IOLog("[gpu scanout wait timeout] method=%u key=0x%llx elapsed_us=%u saw_wake=%u wake_state=%u wake_gen=%u cancelled=%u count=%u\n",
                  timeoutLog.method,(unsigned long long)timeoutLog.key,timeoutLog.elapsed_us,
                  timeoutLog.saw_wake,timeoutLog.wake_state,timeoutLog.wake_gen,
                  timeoutLog.cancelled?1u:0u,timeoutLog.count);
        if(isWs && alloc && began) {
            const uint64_t us=microseconds(began,dispatched);
            __atomic_fetch_add(&g.wsMemCount,1ull,__ATOMIC_RELAXED);
            __atomic_fetch_add(&g.wsMemUsSum,us,__ATOMIC_RELAXED);
            atomicMaxU64(&g.wsMemUsMax,us);
        } else if(measureMem && beforeLock) {
            const uint64_t us=microseconds(beforeLock,dispatched);
            __atomic_fetch_add(&g.wsMemCount,1ull,__ATOMIC_RELAXED);
            __atomic_fetch_add(&g.wsMemUsSum,us,__ATOMIC_RELAXED);
            atomicMaxU64(&g.wsMemUsMax,us);
        }
        if(report.count) {
            const uint64_t gapDenom=report.count>1?(report.count-1):1;
            IOLog("MuyuGpu: WindowServer submits %llu in %u ms: lock mean %u max %u us, dispatch mean %u max %u us, gap mean %u max %u us\n",
                  (unsigned long long)report.count,microseconds(report.start,dispatched)/1000,
                  microseconds(0,report.wait/report.count),microseconds(0,report.maxWait),
                  microseconds(0,report.dispatch/report.count),microseconds(0,report.maxDispatch),
                  microseconds(0,report.gapSum/gapDenom),microseconds(0,report.gapMax));
            IOLog("MuyuGpu: WindowServer ABI 10s: wait=%llu(mean %u max %u us fast=%llu) alloc=%llu imp=%llu map=%llu free=%llu stat=%llu mem=%llu(mean %u max %u us)\n",
                  (unsigned long long)rWaitCount,rWaitCount?uint32_t(rWaitUsSum/rWaitCount):0u,uint32_t(rWaitUsMax),
                  (unsigned long long)rWaitFast,(unsigned long long)report.boAlloc,(unsigned long long)rBoImp,
                  (unsigned long long)report.boMap,(unsigned long long)report.boFree,(unsigned long long)report.getStatus,
                  (unsigned long long)rMemCount,rMemCount?uint32_t(rMemUsSum/rMemCount):0u,uint32_t(rMemUsMax));
        }
        if(segReport.count) {
            IOLog("MuyuGpu: WindowServer submit-segs 10s (n=%llu acq_sync=%llu): wait_lock mean %u max %u us, retire_sync mean %u max %u us, publish mean %u max %u us, framed mean %u max %u us, tail mean %u max %u us\n",
                  (unsigned long long)segReport.count,(unsigned long long)segReport.acqSync,
                  microseconds(0,segReport.waitLock/segReport.count),microseconds(0,segReport.maxWaitLock),
                  microseconds(0,segReport.retireSync/segReport.count),microseconds(0,segReport.maxRetireSync),
                  microseconds(0,segReport.publish/segReport.count),microseconds(0,segReport.maxPublish),
                  microseconds(0,segReport.framed/segReport.count),microseconds(0,segReport.maxFramed),
                  microseconds(0,segReport.tail/segReport.count),microseconds(0,segReport.maxTail));
        }
        const bool taken=offered && !pages.descriptor;
        NativeAdrenoMemory::discardSystem(&pages);
        if(freed.descriptor) {native_adreno_freed_outside=native_adreno_freed_outside+1;NativeAdrenoMemory::discardSystem(&freed);}
        if(freedImp.descriptor) {native_adreno_freed_outside=native_adreno_freed_outside+1;NativeAdrenoMemory::discardImported(&freedImp);}
        if(alloc && request.bytes>=(UINT64_C(256)<<10))
            if(void (*hook)(const NativeAdrenoBoTrace *)=native_adreno_bo_hook) {
                NativeAdrenoBoTrace trace{};
                trace.entered=began;trace.kib=uint32_t(request.bytes>>10);
                trace.flags=(NativeAdrenoUserClient::systemWriteCombined()?1u:0u)|(taken?2u:0u)|(cleaned?4u:0u)|(offered?8u:0u);
                trace.limit_us=microseconds(began,limited);
                trace.create_us=microseconds(limited,offered?made:prepared);
                trace.wire_us=offered?microseconds(made,wired):0;
                trace.clean_us=offered?microseconds(wired,prepared):0;
                trace.lock_us=microseconds(prepared,locked);trace.dispatch_us=microseconds(locked,dispatched);
                trace.discard_us=microseconds(dispatched,mach_absolute_time());trace.spans=spans;trace.status=int32_t(status);
                hook(&trace);
            }
    }
    if(method==NativeAdrenoMethodWaitFence || isSubmitMethod(method))
        native_adreno_fence_page_refresh();
    native_adreno_metal_diag.inflight=0;
    __atomic_fetch_add(&native_adreno_metal_diag.calls,1,__ATOMIC_RELAXED);
    native_adreno_metal_diag.last_selector=method;
    native_adreno_metal_diag.last_status=uint32_t(status);
    return status;
}
IOReturn AGXDeviceUserClient::run(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size)
{
    uint64_t lockClock[LockClockWords]={};
    const uint64_t entered=mach_absolute_time();
    const IOReturn status=runTimed(method,input,input_size,output,output_size,lockClock);
    if(NativeAdrenoCallRec *ring=native_adreno_call_ring) {
        const uint32_t held=microseconds(0,lockClock[LockHeld])/16;
        const uint32_t n=__atomic_fetch_add(&native_adreno_call_count,1,__ATOMIC_RELAXED);
        NativeAdrenoCallRec &r=ring[n&262143];
        r.entered=entered;r.us=microseconds(entered,mach_absolute_time());r.lock_us=microseconds(0,lockClock[LockWaited]);
        r.method=uint16_t(method);r.held16=uint16_t(held>0xffff?0xffff:held);r.pid=proc_selfpid();
        r.status=uint32_t(status);
        r.kib=method==NativeAdrenoMethodBoAlloc && input && input_size==sizeof(NativeAdrenoAbiBoAlloc)?
            uint32_t(static_cast<const NativeAdrenoAbiBoAlloc *>(input)->bytes>>10):0;
    }
    return status;
}
/* The processes' notes (NativeAdrenoMethodNote): rows of [words used, pid, the record's words], 512 of each kind, allocated at the first
 * note (the kernel's data segment has no room for them as arrays). The board's export reads the two pointers. */
enum { NativeAdrenoNoteRows = 512, NativeAdrenoNoteRowWords = 2+NativeAdrenoNoteWords };
extern "C" {volatile uint32_t *native_adreno_pass_log=nullptr;volatile uint32_t native_adreno_pass_count;
volatile uint32_t *native_adreno_pipe_log=nullptr;volatile uint32_t native_adreno_pipe_count;}
static volatile uint32_t *noteRows(volatile uint32_t **slot)
{
    volatile uint32_t *rows=*slot;
    if(rows)return rows;
    uint32_t *fresh=static_cast<uint32_t *>(IOMallocZero(NativeAdrenoNoteRows*NativeAdrenoNoteRowWords*sizeof(uint32_t)));
    if(!fresh)return nullptr;
    volatile uint32_t *expected=nullptr;
    if(!__atomic_compare_exchange_n(slot,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        IOFree(fresh,NativeAdrenoNoteRows*NativeAdrenoNoteRowWords*sizeof(uint32_t));
        return expected;
    }
    return fresh;
}
static void recordDisplayHoldReject(uint32_t reason,uint32_t uid,uint32_t op,size_t inSize,size_t outSize)
{
    __atomic_add_fetch(&g.displayHoldRej,1ull,__ATOMIC_RELAXED);
    __atomic_store_n(&g.displayHoldLastRej,reason,__ATOMIC_RELAXED);
    __atomic_store_n(&g.displayHoldLastRejUid,uid,__ATOMIC_RELAXED);
    __atomic_store_n(&g.displayHoldLastRejOp,op,__ATOMIC_RELAXED);
    __atomic_store_n(&g.displayHoldLastRejIn,uint32_t(inSize),__ATOMIC_RELAXED);
    __atomic_store_n(&g.displayHoldLastRejOut,uint32_t(outSize),__ATOMIC_RELAXED);
    if(reason<32u) {
        const uint32_t bit=1u<<reason;
        const uint32_t prev=__atomic_fetch_or(&g.displayHoldRejLoggedMask,bit,__ATOMIC_RELAXED);
        if(!(prev&bit))
            IOLog("NativeAdreno: DisplayHold reject reason=%u uid=%u op=%u in=%zu out=%zu pid=%d\n",
                  reason,uid,op,inSize,outSize,proc_selfpid());
    }
}
static void recordDisplayHoldOk(uint32_t op,int32_t pid,uint64_t ticket)
{
    __atomic_add_fetch(&g.displayHoldOk,1ull,__ATOMIC_RELAXED);
    uint32_t expected=0;
    if(__atomic_compare_exchange_n(&g.displayHoldOkLogged,&expected,1u,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))
        IOLog("NativeAdreno: DisplayHold first ok op=%u pid=%d ticket=%llu\n",op,pid,(unsigned long long)ticket);
}
IOReturn AGXDeviceUserClient::displayHoldCall(const void *input,size_t input_size,void *output,size_t output_size)
{
    __atomic_add_fetch(&g.displayHoldReq,1ull,__ATOMIC_RELAXED);
    const uid_t uid=kauth_getuid();
    if(uid!=0 && uid!=88) {
        recordDisplayHoldReject(kDisplayHoldRejUid,uint32_t(uid),0u,input_size,output_size);
        return kIOReturnNotPrivileged;
    }
    if(!input || input_size!=sizeof(NativeAdrenoAbiDisplayHold) || !output || output_size!=sizeof(NativeAdrenoAbiDisplayHoldReply)) {
        recordDisplayHoldReject(kDisplayHoldRejSize,uint32_t(uid),0u,input_size,output_size);
        return kIOReturnBadArgument;
    }
    NativeAdrenoAbiDisplayHold req{};
    memcpy(&req,input,sizeof(req));
    if(req.reserved) {
        recordDisplayHoldReject(kDisplayHoldRejReserved,uint32_t(uid),req.op,input_size,output_size);
        return kIOReturnBadArgument;
    }
    if(!g.lock) {
        recordDisplayHoldReject(kDisplayHoldRejNotReady,uint32_t(uid),req.op,input_size,output_size);
        return kIOReturnNotReady;
    }
    NativeAdrenoAbiDisplayHoldReply reply{};
    const int32_t pid=proc_selfpid();
    if(req.op==kDisplayHoldOpTakeOrEnd && req.ticket==0) {
        IOLockLock(g.lock);
        const uint64_t ticket=g.displayHold.take(this,pid);
        IOLockUnlock(g.lock);
        if(ticket) {
            __atomic_add_fetch(&g.displayHoldTicketed,1ull,__ATOMIC_RELAXED);
            recordDisplayHoldOk(req.op,pid,ticket);
        } else {
            recordDisplayHoldReject(kDisplayHoldRejFull,uint32_t(uid),req.op,input_size,output_size);
        }
        MUYU_GPU_TRACE(kErhaiTraceGpuDisplayHold,ticket?1u:2u,ticket?uint32_t(ticket):uint32_t(pid),ticket?uint32_t(pid):0u);
        reply.ticket=ticket;
    } else if(req.op==kDisplayHoldOpTakeOrEnd) {
        uint64_t boundSeqno=0;
        IOLockLock(g.lock);
        const bool ended=g.displayHold.end(this,pid,req.ticket,&boundSeqno);
        if(ended)IOLockWakeup(g.lock,&g.displayHoldWait,false);
        IOLockUnlock(g.lock);
        if(!ended) {
            recordDisplayHoldReject(kDisplayHoldRejEndNotFound,uint32_t(uid),req.op,input_size,output_size);
            return kIOReturnNotFound;
        }
        recordDisplayHoldOk(req.op,pid,req.ticket);
        MUYU_GPU_TRACE(kErhaiTraceGpuDisplayHold,3u,uint32_t(req.ticket),uint32_t(boundSeqno));
        reply.ticket=req.ticket;
    } else if(req.op==kDisplayHoldOpAbandon) {
        IOLockLock(g.lock);
        const bool abandoned=g.displayHold.abandon(this,req.ticket);
        if(abandoned)IOLockWakeup(g.lock,&g.displayHoldWait,false);
        IOLockUnlock(g.lock);
        if(!abandoned) {
            recordDisplayHoldReject(kDisplayHoldRejAbandonNotFound,uint32_t(uid),req.op,input_size,output_size);
            return kIOReturnNotFound;
        }
        recordDisplayHoldOk(req.op,pid,req.ticket);
        MUYU_GPU_TRACE(kErhaiTraceGpuDisplayHold,4u,uint32_t(req.ticket),uint32_t(pid));
        reply.ticket=req.ticket;
    } else if(req.op==kDisplayHoldOpNoteSync) {
        __atomic_add_fetch(&g.displayHoldSync,1ull,__ATOMIC_RELAXED);
        recordDisplayHoldOk(req.op,pid,0ull);
        MUYU_GPU_TRACE(kErhaiTraceGpuDisplayHold,5u,uint32_t(pid),0u);
        reply.ticket=0;
    } else {
        recordDisplayHoldReject(kDisplayHoldRejBadOp,uint32_t(uid),req.op,input_size,output_size);
        return kIOReturnBadArgument;
    }
    memcpy(output,&reply,sizeof(reply));
    return kIOReturnSuccess;
}
IOReturn AGXDeviceUserClient::runTimed(uint32_t method,const void *input,size_t input_size,void *output,size_t output_size,uint64_t *lockWait)
{
    if(handoffOnly_ && method==17u)return displayHoldCall(input,input_size,output,output_size);
    if(!handoffOnly_ && method==17u && input_size==sizeof(NativeAdrenoAbiDisplayHold) &&
       output_size==sizeof(NativeAdrenoAbiDisplayHoldReply))
        recordDisplayHoldReject(kDisplayHoldRejNonHandoffTunnel17,uint32_t(kauth_getuid()),0u,input_size,output_size);
    if(handoffOnly_ && method==NativeAdrenoMethodSetMetadata && isCompositor_ && g.reportInterval &&
       input && input_size==sizeof(NativeAdrenoAbiMetadata) && !output_size) {
        const auto *meta=static_cast<const NativeAdrenoAbiMetadata *>(input);
        if(meta->bytes>=2 && meta->text[0]=='P' && meta->text[1]==' ') {
            const uint32_t n=meta->bytes<sizeof(meta->text)?meta->bytes:uint32_t(sizeof(meta->text));
            IOLog("MuyuGpu: WS-Metal %.*s\n",int(n-2),meta->text+2);
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    }
    if(method==NativeGpuTraceMethod) {
        if(!input || input_size!=sizeof(NativeGpuTraceRecord) || output_size)return kIOReturnBadArgument;
        const auto *record=static_cast<const NativeGpuTraceRecord *>(input);
        if(record->event==GpuTraceScanoutHandoff) {
            if(!g.scanout_claim_lock)return kIOReturnNotReady;
            /* Lock order: g.lock -> g.scanout_claim_lock (never reverse). */
            IOLockLock(g.lock);
            if(!live_ || !scanoutProducer_ || scanoutTask_!=current_task() || g.scanout_clients!=1u) {
                IOLockUnlock(g.lock);
                return kIOReturnNotPermitted;
            }
            const uint64_t taskKey=uint64_t(uintptr_t(current_task()));
            const uint64_t threadKey=thread_tid(current_thread());
            const uint64_t nowUs=g.clock.now_us?g.clock.now_us(g.clock.cookie):0ull;
            IOLockLock(g.scanout_claim_lock);
            gScanoutClaims.clear(taskKey,threadKey);
            const auto *v=record->value;
            const uint32_t fence=uint32_t(v[2]);
            const auto issued=gScanoutSubmits[fence&127u];
            if(v[0] && v[0]<=UINT32_MAX && v[1]>lastScanoutCommand_ && v[2]==fence &&
               fence && fence==g.scanout_latest_fence && issued.fence==fence &&
               scanoutEpochMatchesLocked(issued) && v[3] && v[4] && v[5]) {
                lastScanoutCommand_=v[1];
                gScanoutClaims.put(taskKey,threadKey,nowUs,v[1],uint32_t(v[0]),
                                   uint32_t(v[3]),uint32_t(v[4]),uint32_t(v[5]),issued);
            }
            IOLockUnlock(g.scanout_claim_lock);
            IOLockUnlock(g.lock);
            return kIOReturnSuccess;
        }
        if(record->event!=GpuTraceThread && record->event!=GpuTraceProblem && record->event!=GpuTraceTurnipPass &&
           record->event!=GpuTraceTurnipGmemSide && record->event!=GpuTraceTurnipAttachment)return kIOReturnBadArgument;
        native_gpu_trace_record(record->event,proc_selfpid(),record->value,12);
        return kIOReturnSuccess;
    }

    if(method>=NativeAdrenoHandoffBase && method<=NativeAdrenoHandoffLast)
        return native_gop_handoff_call(method-NativeAdrenoHandoffBase,current_task(),input,input_size,output,output_size);
    if(handoffOnly_ && method!=NativeAdrenoExportMethod)return kIOReturnUnsupported;
    if(method==NativeAdrenoExportMethod) {
        struct Piece {uint32_t generation,total,offset,bytes;};
        char caller[20]={};proc_selfname(caller,sizeof caller);
        Piece piece{};
        if(input && input_size>=sizeof(piece))memcpy(&piece,input,sizeof(piece));
        const bool valid=!output_size && input && input_size>=sizeof(piece) && piece.bytes && piece.bytes<=NativeAdrenoExportMaxPiece &&
            input_size==sizeof(piece)+piece.bytes && !strncmp(caller,UKE_RENDER_SERVER_NAME,sizeof caller);
        const int stored=valid && boot_log_export_put?boot_log_export_put(piece.generation,piece.total,piece.offset,
            static_cast<const uint8_t *>(input)+sizeof(piece),piece.bytes):-1;
        if(stored) {native_adreno_export_stats[1]=native_adreno_export_stats[1]+1;return kIOReturnBadArgument;}
        native_adreno_export_stats[0]=native_adreno_export_stats[0]+1;
        native_adreno_export_stats[2]=piece.generation;native_adreno_export_stats[3]=piece.total;
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoMethodBoCpuUnmap) {
        /* Validate (handle, token, reserved, leases) under g.lock BEFORE touching any view, so an invalid call never
         * tears down a live BO's view, and keep leases >= 1 with v->dropping set while removeMappingForDescriptor runs
         * unlocked so neither BoFree nor a concurrent BoCpuMap/clientMemoryForType can race the teardown. */
        if(!input || input_size!=sizeof(NativeAdrenoAbiBoCpuUnmap) || output_size)return kIOReturnBadArgument;
        NativeAdrenoAbiBoCpuUnmap req{};
        memcpy(&req,input,sizeof(req));
        native_adreno_metal_diag.inflight=method+1;
        native_adreno_metal_diag.inflight_since_calls=__atomic_load_n(&native_adreno_metal_diag.calls,__ATOMIC_RELAXED);
        IOReturn status=kIOReturnNotReady;
        lockTimed(lockWait);
        for(;;) {
            View *w=viewSlot(req.token);
            if(!w || !w->dropping)break;
            IOLockSleep(g.lock,&g.viewDropWait,THREAD_UNINT);
        }
        uint32_t leases=0;
        const IOReturn valid=live_?core_->checkCpuUnmap(&req,&leases):kIOReturnNotReady;
        if(valid!=kIOReturnSuccess) {
            status=live_?core_->dispatch(method,&req,sizeof(req),output,output_size,&g.clock):kIOReturnNotReady;
            unlockTimed(lockWait);
        } else if(leases>1) {
            status=core_->dispatch(method,&req,sizeof(req),output,output_size,&g.clock);
            if(!status)__atomic_fetch_add(&native_adreno_view_kept,1,__ATOMIC_RELAXED);
            unlockTimed(lockWait);
        } else {
            IOMemoryDescriptor *staleView=nullptr;
            if(View *v=viewSlot(req.token); v && v->descriptor && v->token==req.token) {
                staleView=v->descriptor;
                v->descriptor=nullptr;v->token=0;v->options=0;v->dropping=true;
            }
            if(staleView) {
                unlockTimed(lockWait);
                while(removeMappingForDescriptor(staleView))
                    __atomic_fetch_add(&native_adreno_metal_diag.forced_unmaps,1,__ATOMIC_RELAXED);
                staleView->release();
                lockTimed(lockWait);
                if(View *v=viewSlot(req.token))v->dropping=false;
                IOLockWakeup(g.lock,&g.viewDropWait,false);
            }
            status=live_?core_->dispatch(method,&req,sizeof(req),output,output_size,&g.clock):kIOReturnNotReady;
            unlockTimed(lockWait);
        }
        native_adreno_metal_diag.inflight=0;
        __atomic_fetch_add(&native_adreno_metal_diag.calls,1,__ATOMIC_RELAXED);
        native_adreno_metal_diag.last_selector=method;
        native_adreno_metal_diag.last_status=uint32_t(status);
        return status;
    }
    if(method==NativeAdrenoMethodNote) {
        /* Rows for the board's export (BootDiagExport.c, rows G and L): kind, the caller's pid and the record's words. A slot is claimed with
         * one atomic add, so processes noting at once never share a row; a reader that laps a writer sees one torn row at worst. */
        if(!input || input_size!=sizeof(NativeAdrenoAbiNote) || output_size)return kIOReturnBadArgument;
        NativeAdrenoAbiNote note{};
        memcpy(&note,input,sizeof(note));
        if((note.kind!=NativeAdrenoNotePass && note.kind!=NativeAdrenoNotePipeline) || note.count>NativeAdrenoNoteWords)return kIOReturnBadArgument;
        const bool pass=note.kind==NativeAdrenoNotePass;
        volatile uint32_t *count=pass?&native_adreno_pass_count:&native_adreno_pipe_count;
        volatile uint32_t *rows=noteRows(pass?&native_adreno_pass_log:&native_adreno_pipe_log);
        if(!rows)return kIOReturnNoMemory;
        const uint32_t n=__atomic_fetch_add(count,1,__ATOMIC_RELAXED);
        volatile uint32_t *row=rows+(n%NativeAdrenoNoteRows)*NativeAdrenoNoteRowWords;
        row[0]=note.count;row[1]=uint32_t(proc_selfpid());
        for(uint32_t i=0;i<NativeAdrenoNoteWords;++i)row[2+i]=i<note.count?note.words[i]:0;
        return kIOReturnSuccess;
    }
    if(method==NativeAdrenoMethodSetPriority) {
        /* The GPU priorities this process's Metal queues asked for (MTLGPUPriority numbering): the frontend reports its queues'
         * strongest to its device, which forwards it here once. The switch between the two rings takes the foreground value while
         * the process renders visible UI and the background one otherwise (the process's GPU role, task_get_gpu_role). */
        if(!input || input_size!=sizeof(NativeAdrenoAbiPriority) || output_size)return kIOReturnBadArgument;
        NativeAdrenoAbiPriority request{};
        memcpy(&request,input,sizeof(request));
        if(request.foreground>5 || request.background>5)return kIOReturnBadArgument;
        lockTimed(lockWait);
        const IOReturn status=live_?core_->setPriority(request.foreground,request.background):kIOReturnNotReady;
        unlockTimed(lockWait);
        native_adreno_metal_diag.inflight=0;
        __atomic_fetch_add(&native_adreno_metal_diag.calls,1,__ATOMIC_RELAXED);
        native_adreno_metal_diag.last_selector=method;
        native_adreno_metal_diag.last_status=uint32_t(status);
        return status;
    }
    if(method==NativeAdrenoMethodBoImport) {
        /* The pages belong to the task making this call (an external method runs in the caller's context). */
        if(!input || input_size!=sizeof(NativeAdrenoAbiBoImport) || !output || output_size!=sizeof(NativeAdrenoAbiBoAllocReply))
            return kIOReturnBadArgument;
        NativeAdrenoAbiBoImport request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoAllocReply reply{};
        native_adreno_metal_diag.inflight=method+1;
        const bool isWsImp=g.reportInterval && isCompositor_;
        const uint64_t tImp0=isWsImp?mach_absolute_time():0;
        lockTimed(lockWait);
        const bool isLive=live_;
        const uint64_t limit=isLive?core_->boLimit():0;
        const uint32_t bits=isLive?core_->outputBits():0;
        unlockTimed(lockWait);
        NativeAdrenoImportedPages imp{};
        bool preparedAttempted=false;
        if(isLive && request.address && !((request.address|request.bytes)&4095) && request.bytes && request.bytes<=limit) {
            preparedAttempted=true;
            (void)NativeAdrenoMemory::prepareImported(current_task(),request.address,(size_t)request.bytes,bits,(size_t)request.bytes,&imp);
        }
        lockTimed(lockWait);
        if(live_ && preparedAttempted)core_->offerImportedPages(&imp);
        const IOReturn status=live_?core_->importBo(&request,current_task(),&reply):kIOReturnNotReady;
        if(live_ && preparedAttempted)core_->offerImportedPages(nullptr);
        unlockTimed(lockWait);
        NativeAdrenoMemory::discardImported(&imp);
        if(isWsImp) {
            const uint64_t us=microseconds(tImp0,mach_absolute_time());
            __atomic_fetch_add(&g.wsBoImport,1ull,__ATOMIC_RELAXED);
            __atomic_fetch_add(&g.wsMemCount,1ull,__ATOMIC_RELAXED);
            __atomic_fetch_add(&g.wsMemUsSum,us,__ATOMIC_RELAXED);
            atomicMaxU64(&g.wsMemUsMax,us);
        }
        native_adreno_metal_diag.inflight=0;
        __atomic_fetch_add(&native_adreno_metal_diag.calls,1,__ATOMIC_RELAXED);
        native_adreno_metal_diag.last_selector=method;
        native_adreno_metal_diag.last_status=uint32_t(status);
        if(!status)memcpy(output,&reply,sizeof(reply));
        return status;
    }
    // Refresh DPU UBWC scanout mode unlocked before runCore() takes g.lock so QUERY never nests sysctl_lock.
    if (method == NativeAdrenoMethodQuery) native_adreno_refresh_dpu_ubwc_scanout_mode();
    return runCore(this,method,input,input_size,output,output_size,lockWait,false);
}
IOReturn AGXDeviceUserClient::action(OSObject *target,void *,IOExternalMethodArguments *arguments)
{
    AGXDeviceUserClient *connection=OSDynamicCast(AGXDeviceUserClient,target);
    if(!connection || !arguments)return kIOReturnBadArgument;
    return connection->run(arguments->selector,arguments->structureInput,arguments->structureInputSize,
        arguments->structureOutput,arguments->structureOutputSize);
}
/* Seatbelt's arm64 IOAccelerator/AGXDeviceUserClient message filter (com.apple.WebKit.GPUProcess.sb)
 * silently allows selectors {0, 2, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 21, ...} while selectors {1, 3, 4, 18}
 * fall through to (allow (with report) (with telemetry)), spamming dmesg on every BO/IOSurface creation.
 * Accept silent-allowlisted aliases 10/14/15/21 alongside legacy 1/3/4/18, and keep 16/17 for GpuWindows. */
static inline uint32_t normalizeTurnipSelector(uint32_t selector)
{
    return gpuNormalizeTurnipSelector(selector);
}
IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *,OSObject *target,void *reference)
{
    if(turnip_)return turnip_->externalMethod(normalizeTurnipSelector(selector),arguments);
    if(glSurfaceOnly_)return handleGlSurfaceMethod(selector,arguments);
    if(selector==NativeGpuTraceMethod && arguments)
        return run(selector,arguments->structureInput,arguments->structureInputSize,
                   arguments->structureOutput,arguments->structureOutputSize);
    /* One entry per ABI method; sizes are the exact wire records. */
    static const IOExternalMethodDispatch table[]={
        {&action,0,0,0,sizeof(NativeAdrenoAbiParams)},
        {&action,0,sizeof(NativeAdrenoAbiBoAlloc),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoMap),0,sizeof(NativeAdrenoAbiBoMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoFree),0,0},
        {&action,0,sizeof(NativeAdrenoAbiSubmit),0,sizeof(NativeAdrenoAbiSubmitReply)},
        {&action,0,sizeof(NativeAdrenoAbiWaitFence),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiTimestamp)},
        {&action,0,0,0,sizeof(NativeAdrenoAbiStatus)},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,0},
        {&action,0,sizeof(NativeAdrenoAbiMetadata),0,sizeof(NativeAdrenoAbiMetadata)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,sizeof(NativeAdrenoAbiQueueReply)},
        {&action,0,sizeof(NativeAdrenoAbiQueue),0,0},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuMap),0,sizeof(NativeAdrenoAbiBoCpuMapReply)},
        {&action,0,sizeof(NativeAdrenoAbiBoCpuUnmap),0,0},
        {&action,0,0,0,sizeof(NativeAdrenoAbiDeviceInfo)},
        {&action,0,sizeof(NativeAdrenoAbiBoImport),0,sizeof(NativeAdrenoAbiBoAllocReply)},
        {&action,0,sizeof(NativeAdrenoAbiPriority),0,0},
        {&action,0,sizeof(NativeAdrenoAbiNote),0,0},
        {&action,0,sizeof(NativeAdrenoAbiSubmitManifest),0,sizeof(NativeAdrenoAbiSubmitReply)},
        {&action,0,sizeof(NativeAdrenoAbiSurfaceGenQuery),0,sizeof(NativeAdrenoAbiSurfaceGenReply)},
        {&action,0,kIOUCVariableStructureSize,0,sizeof(NativeAdrenoAbiSubmitReply)}};
    __atomic_fetch_add(&native_adreno_metal_diag.ext_entries,1,__ATOMIC_RELAXED);
    if(selector<256)__atomic_fetch_or(&native_adreno_metal_diag.sel_bits[selector>>5],1u<<(selector&31),__ATOMIC_RELAXED);
    /* Tunnel. The sandbox resolves a filter policy for this class at open time and then admits only the selectors its profile lists,
     * so which selector numbers reach this object is decided outside the driver. A tunnel call carries the real ABI method in its
     * first eight bytes and may use ANY admitted selector: {magic, method, payload...} in, the method's exact output out. Method
     * 0xffffffff is a probe that only proves the selector was admitted. */
    if(arguments && arguments->structureInput && arguments->structureInputSize>=8 &&
        static_cast<const uint32_t *>(arguments->structureInput)[0]==NativeAdrenoTunnelMagic) {
        const uint32_t *header=static_cast<const uint32_t *>(arguments->structureInput);
        const uint32_t method=header[1];
        if(method==0xffffffffu) {
            __atomic_fetch_add(&native_adreno_metal_diag.probes,1,__ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
        const size_t tableCount=sizeof(table)/sizeof(table[0]);
        if(!nativeAdrenoTunnelAllowed(handoffOnly_,isCompositor_,method,tableCount)) {
            native_adreno_metal_diag.ext_status=uint32_t(kIOReturnUnsupported);
            return kIOReturnUnsupported;
        }
        const size_t payloadIn=arguments->structureInputSize-8u;
        const size_t payloadOut=arguments->structureOutputSize;
        if(method>=1u && method<=tableCount && !handoffOnly_) {
            const IOExternalMethodDispatch &spec=table[method-1u];
            if((spec.checkStructureInputSize!=kIOUCVariableStructureSize && payloadIn!=spec.checkStructureInputSize) ||
               (spec.checkStructureOutputSize!=kIOUCVariableStructureSize && payloadOut!=spec.checkStructureOutputSize)) {
                native_adreno_metal_diag.ext_status=uint32_t(kIOReturnBadArgument);
                return kIOReturnBadArgument;
            }
        }
        if(handoffOnly_ && method==17u &&
           (arguments->scalarInputCount || arguments->scalarOutputCount ||
            payloadIn!=sizeof(NativeAdrenoAbiDisplayHold) || payloadOut!=sizeof(NativeAdrenoAbiDisplayHoldReply))) {
            native_adreno_metal_diag.ext_status=uint32_t(kIOReturnBadArgument);
            return kIOReturnBadArgument;
        }
        __atomic_fetch_add(&native_adreno_metal_diag.tunnel_calls,1,__ATOMIC_RELAXED);
        const IOReturn tunneled=run(method,reinterpret_cast<const uint8_t *>(arguments->structureInput)+8,
            payloadIn,arguments->structureOutput,payloadOut);
        native_adreno_metal_diag.ext_status=uint32_t(tunneled);
        return tunneled;
    }
    native_adreno_metal_diag.ext_selector=selector;
    native_adreno_metal_diag.ext_in=arguments?arguments->structureInputSize:0xffff;
    native_adreno_metal_diag.ext_out=arguments?arguments->structureOutputSize:0xffff;
    if(handoffOnly_ && selector==17u) {
        if(!arguments || arguments->scalarInputCount || arguments->scalarOutputCount ||
           arguments->structureInputSize!=sizeof(NativeAdrenoAbiDisplayHold) ||
           arguments->structureOutputSize!=sizeof(NativeAdrenoAbiDisplayHoldReply))
            recordDisplayHoldReject(kDisplayHoldRejExtDispatch,uint32_t(kauth_getuid()),
                                    arguments?arguments->scalarInputCount:0u,
                                    arguments?arguments->structureInputSize:0u,
                                    arguments?arguments->structureOutputSize:0u);
        static const IOExternalMethodDispatch holdDispatch={
            &action,0,sizeof(NativeAdrenoAbiDisplayHold),0,sizeof(NativeAdrenoAbiDisplayHoldReply)};
        const IOReturn result=IOUserClient::externalMethod(selector,arguments,
            const_cast<IOExternalMethodDispatch *>(&holdDispatch),target?target:this,reference);
        native_adreno_metal_diag.ext_status=uint32_t(result);
        return result;
    }
    if(!handoffOnly_ && selector==17u && arguments &&
       arguments->structureInputSize==sizeof(NativeAdrenoAbiDisplayHold) &&
       arguments->structureOutputSize==sizeof(NativeAdrenoAbiDisplayHoldReply))
        recordDisplayHoldReject(kDisplayHoldRejNonHandoffSel17,uint32_t(kauth_getuid()),0u,
                                arguments->structureInputSize,arguments->structureOutputSize);
    if(selector<1 || selector>sizeof(table)/sizeof(table[0])) {
        native_adreno_metal_diag.ext_status=uint32_t(kIOReturnUnsupported);
        return kIOReturnUnsupported;
    }
    const IOReturn result=IOUserClient::externalMethod(selector,arguments,const_cast<IOExternalMethodDispatch *>(&table[selector-1]),
        target?target:this,reference);
    native_adreno_metal_diag.ext_status=uint32_t(result);
    return result;
}
void AGXDeviceUserClient::releaseGlSurfaceState()
{
    if(!gGlSurfaceLock || !owningTask_)return;
    for(;;) {
        OSObject *toDrop[native_adreno_gl::kMaxSurfacesPerTask*2u];
        unsigned dropCount=0u;
        IOLockLock(gGlSurfaceLock);
        glClosed_=true;
        const bool done=gGlSurfaces.detachClient(owningTask_,this,surfaceSid_,glBrokerUsed_,
                                                 toDrop,native_adreno_gl::kMaxSurfacesPerTask*2u,dropCount);
        IOLockUnlock(gGlSurfaceLock);
        for(unsigned i=0u;i<dropCount;++i)toDrop[i]->release();
        if(done)break;
    }
}
IOReturn AGXDeviceUserClient::handleGlSurfaceMethod(uint32_t selector,IOExternalMethodArguments *arguments)
{
    if(!arguments || !gGlSurfaceLock)return kIOReturnNotReady;
    if(!owningTask_ || current_task()!=owningTask_)return kIOReturnNotPrivileged;
    switch(selector) {
    case NativeAdrenoGlSelGetState:
        if(arguments->scalarOutput && arguments->scalarOutputCount>=1u) {
            arguments->scalarOutput[0]=1u; /* kIOAccelSurfaceStateIdleBit */
            arguments->scalarOutputCount=1u;
        }
        return kIOReturnSuccess;
    case NativeAdrenoGlSelSetIdMode: {
        if(!arguments->scalarInput || arguments->scalarInputCount<2u)return kIOReturnBadArgument;
        const uint32_t sid=uint32_t(arguments->scalarInput[0]);
        const uint32_t flags=uint32_t(arguments->scalarInput[1]);
        if(!sid)return kIOReturnBadArgument;
        IOLockLock(gGlSurfaceLock);
        if(glClosed_) {
            IOLockUnlock(gGlSurfaceLock);
            return kIOReturnNotOpen;
        }
        const int rc=gGlSurfaces.setIdMode(owningTask_,sid,flags,surfaceSid_);
        IOLockUnlock(gGlSurfaceLock);
        if(rc==0)return kIOReturnSuccess;
        if(rc==2)return kIOReturnNotFound;
        if(rc==3)return kIOReturnNoResources;
        return kIOReturnBadArgument;
    }
    case NativeAdrenoGlSelSetScale:
    case NativeAdrenoGlSelFlush:
        return kIOReturnSuccess;
    case NativeAdrenoGlSelSetShapeBacking:
    case NativeAdrenoGlSelSetShape:
    case NativeAdrenoGlSelSetShapeBackingLen: {
        int16_t bounds[4]={};
        const bool haveBounds=(arguments->structureInput && arguments->structureInputSize>=12u);
        if(haveBounds)memcpy(bounds,static_cast<const uint8_t *>(arguments->structureInput)+4,sizeof(bounds));
        IOLockLock(gGlSurfaceLock);
        if(glClosed_) {
            IOLockUnlock(gGlSurfaceLock);
            return kIOReturnNotOpen;
        }
        const bool ok=gGlSurfaces.setBounds(owningTask_,surfaceSid_,haveBounds?bounds[2]:0,haveBounds?bounds[3]:0);
        IOLockUnlock(gGlSurfaceLock);
        return ok?kIOReturnSuccess:kIOReturnNotReady;
    }
    case NativeAdrenoGlSelControl: {
        if(!arguments->scalarInput || arguments->scalarInputCount<2u)return kIOReturnBadArgument;
        const uint32_t param=uint32_t(arguments->scalarInput[0]);
        const uint32_t data=uint32_t(arguments->scalarInput[1]);
        if(param!=NativeAdrenoGlControlGetIOSurfacePort) {
            if(arguments->scalarOutput && arguments->scalarOutputCount>=1u) {
                arguments->scalarOutput[0]=0u;
                arguments->scalarOutputCount=1u;
            }
            return kIOReturnSuccess;
        }
        if(!arguments->scalarOutput || arguments->scalarOutputCount<1u || data>=2u)return kIOReturnBadArgument;
        OSObject *obj=nullptr;
        IOLockLock(gGlSurfaceLock);
        const bool closed=glClosed_;
        if(!closed) {
            obj=gGlSurfaces.lookupBufObj(owningTask_,surfaceSid_,data);
            if(obj)obj->retain();
        }
        IOLockUnlock(gGlSurfaceLock);
        if(closed)return kIOReturnNotOpen;
        if(!obj)return kIOReturnNotFound;
        mach_port_name_t outPort=0;
        const IOReturn kr=IOUserClient::copyPortNameForObjectInTask(owningTask_,obj,&outPort);
        obj->release();
        if(kr!=kIOReturnSuccess || outPort==0)return kr?kr:kIOReturnError;
        arguments->scalarOutput[0]=outPort;
        arguments->scalarOutputCount=1u;
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelBrokerQuery: {
        if(!arguments->scalarInput || arguments->scalarInputCount<1u ||
           !arguments->scalarOutput || arguments->scalarOutputCount<4u)return kIOReturnBadArgument;
        const uint32_t sid=uint32_t(arguments->scalarInput[0]);
        uint32_t w=0u,h=0u;
        uint64_t mode=0ull;
        IOLockLock(gGlSurfaceLock);
        if(glClosed_) {
            IOLockUnlock(gGlSurfaceLock);
            return kIOReturnNotOpen;
        }
        const bool found=gGlSurfaces.query(owningTask_,sid,w,h,mode);
        IOLockUnlock(gGlSurfaceLock);
        arguments->scalarOutput[0]=found?1u:0u;
        arguments->scalarOutput[1]=w;
        arguments->scalarOutput[2]=h;
        arguments->scalarOutput[3]=mode;
        arguments->scalarOutputCount=4u;
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelBrokerRegPorts: {
        if(!arguments->scalarInput || arguments->scalarInputCount<4u ||
           !arguments->scalarOutput || arguments->scalarOutputCount<1u)return kIOReturnBadArgument;
        const uint32_t sid=uint32_t(arguments->scalarInput[0]);
        const mach_port_name_t port0=mach_port_name_t(arguments->scalarInput[1]);
        const mach_port_name_t port1=mach_port_name_t(arguments->scalarInput[2]);
        const uint64_t drawableMode=arguments->scalarInput[3];
        if(!sid || !port0 || !port1)return kIOReturnBadArgument;
        OSObject *obj0=nullptr;
        OSObject *obj1=nullptr;
        const IOReturn kr0=IOUserClient::copyObjectForPortNameInTask(owningTask_,port0,&obj0);
        const IOReturn kr1=IOUserClient::copyObjectForPortNameInTask(owningTask_,port1,&obj1);
        if(kr0!=kIOReturnSuccess || kr1!=kIOReturnSuccess ||
           !obj0 || !obj1 ||
           !obj0->metaCast("IOSurfaceSendRight") || !obj1->metaCast("IOSurfaceSendRight")) {
            if(obj0)obj0->release();
            if(obj1)obj1->release();
            return kIOReturnBadArgument;
        }
        OSObject *oldObjs[2]={nullptr,nullptr};
        uint64_t outGen=0u;
        IOReturn st=kIOReturnSuccess;
        IOLockLock(gGlSurfaceLock);
        if(glClosed_) {
            st=kIOReturnNotOpen;
        } else if(!gGlSurfaces.registerPorts(owningTask_,this,sid,obj0,obj1,drawableMode,outGen,oldObjs,glBrokerUsed_)) {
            st=kIOReturnNoResources;
        }
        IOLockUnlock(gGlSurfaceLock);
        if(st!=kIOReturnSuccess) {
            obj0->release();
            obj1->release();
            return st;
        }
        for(unsigned i=0u;i<2u;++i)if(oldObjs[i])oldObjs[i]->release();
        arguments->scalarOutput[0]=outGen;
        arguments->scalarOutputCount=1u;
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelBrokerUnreg: {
        if(!arguments->scalarInput || arguments->scalarInputCount<2u)return kIOReturnBadArgument;
        const uint32_t sid=uint32_t(arguments->scalarInput[0]);
        const uint64_t gen=arguments->scalarInput[1];
        if(!sid || !gen)return kIOReturnBadArgument;
        OSObject *drop[2]={nullptr,nullptr};
        IOLockLock(gGlSurfaceLock);
        gGlSurfaces.unregisterPorts(owningTask_,sid,gen,drop);
        IOLockUnlock(gGlSurfaceLock);
        for(unsigned i=0u;i<2u;++i)if(drop[i])drop[i]->release();
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}
/* limit > 0 caps the connections ever granted: a plugin that crashes its host process on every launch (the process respawns and
 * loads it again) must not be able to keep a system process in a crash loop, so after the cap further opens are refused. */
static IOLock *ensureGlSurfaceLock()
{
    IOLock *lk=__atomic_load_n(&gGlSurfaceLock,__ATOMIC_ACQUIRE);
    if(lk)return lk;
    IOLock *fresh=IOLockAlloc();
    if(!fresh)return nullptr;
    IOLock *expected=nullptr;
    if(__atomic_compare_exchange_n(&gGlSurfaceLock,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        return fresh;
    IOLockFree(fresh);
    return expected;
}
extern "C" IOService *native_adreno_create_published_service(void)
{
    (void)ensureGlSurfaceLock();
    return new NativeAdrenoGpuPublished;
}
extern "C" IOReturn native_adreno_new_user_client(IOService *provider,task_t owningTask,void *securityID,UInt32 type,
    OSDictionary *properties,IOUserClient **handler,unsigned limit)
{
    if(handler)*handler=nullptr;
    if(!handler)return kIOReturnNotReady;
    if(GpuPublished()!=nullptr) {
        if(type==GpuWindowOpenType && owningTask!=kernel_task) {
            IOUserClient *win=nullptr;
            const IOReturn wst=GpuNewWindowClient(provider,owningTask,securityID,properties,&win);
            if(wst)return wst;
            const uint32_t macf=uint32_t(mac_iokit_check_open(kauth_cred_get(),win,type));
            uint32_t resolver=0xfeedfeed;
            if(gIOUCFilterCallbacks && gIOUCFilterCallbacks->io_filter_resolver) {
                io_filter_policy_t policy=0;
                const IOReturn resolved=gIOUCFilterCallbacks->io_filter_resolver(owningTask,win,type,&policy);
                resolver=uint32_t(resolved);
                if(resolved==kIOReturnSuccess && policy && gIOUCFilterCallbacks->io_filter_release)
                    gIOUCFilterCallbacks->io_filter_release(policy);
            }
            if(macf || resolver!=uint32_t(kIOReturnSuccess)) {
                win->setProperty("NativeSandboxGrant",kOSBooleanTrue);
                __atomic_fetch_add(&native_adreno_metal_diag.grants,1,__ATOMIC_RELAXED);
            }
            *handler=win;
            return kIOReturnSuccess;
        }
        const bool glBroker=(owningTask!=kernel_task && type==NativeAdrenoGlSurfaceOpenType0);
        if(type!=GpuOpenType && !glBroker)return kIOReturnUnsupported;
        if(glBroker && !ensureGlSurfaceLock())return kIOReturnNoMemory;
        auto *connection=new AGXDeviceUserClient;
        if(!connection)return kIOReturnNoMemory;
        if(!connection->initWithTask(owningTask,securityID,type,properties)) {
            connection->release();
            return kIOReturnNoResources;
        }
        bool attached=false;
        if(provider) {
            attached=connection->attach(provider);
            if(!attached || !connection->start(provider)) {
                if(attached)connection->detach(provider);
                connection->release();
                return kIOReturnNoResources;
            }
        }
        if(owningTask!=kernel_task) {
            const uint32_t macf=uint32_t(mac_iokit_check_open(kauth_cred_get(),connection,type));
            uint32_t resolver=0xfeedfeed;
            if(gIOUCFilterCallbacks && gIOUCFilterCallbacks->io_filter_resolver) {
                io_filter_policy_t policy=0;
                const IOReturn resolved=gIOUCFilterCallbacks->io_filter_resolver(owningTask,connection,type,&policy);
                resolver=uint32_t(resolved);
                if(resolved==kIOReturnSuccess && policy && gIOUCFilterCallbacks->io_filter_release)
                    gIOUCFilterCallbacks->io_filter_release(policy);
            }
            if(macf || resolver!=uint32_t(kIOReturnSuccess)) {
                connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
                __atomic_fetch_add(&native_adreno_metal_diag.grants,1,__ATOMIC_RELAXED);
            }
        }
        if(glBroker) {
            connection->setGlSurfaceOnly(owningTask);
            *handler=connection;
            return kIOReturnSuccess;
        }
        const IOReturn mounted=connection->mountTurnip(owningTask);
        if(mounted) {
            if(provider && attached) {
                connection->stop(provider);
                connection->detach(provider);
            }
            connection->release();
            return mounted;
        }
        __atomic_fetch_add(&native_adreno_metal_diag.opens,1,__ATOMIC_RELAXED);
        *handler=connection;
        return kIOReturnSuccess;
    }
    if(!g.published)return kIOReturnNotReady;
    /* Progress markers: open types 0x4147xxxx (xxxx nonzero) are not connections. The plugin sends one before and after each step so
     * that a sandbox that admits neither selectors nor mapping, or a crash, still leaves a trace of how far it got. */
    if((type>>16)==NativeAdrenoPluginOpenType && (type&0xffff)) {
        const uint32_t value=type&0xffff,slot=__atomic_fetch_add(&native_adreno_metal_diag.marks_total,1,__ATOMIC_RELAXED)&15;
        /* Text stream into report2, one character per marker: 0x7fff starts a line, 0x70cc appends character cc. It needs no connection,
         * so the plugin's Turnip watchdog can report while Turnip itself holds its connection slot. Not counted as markers. */
        if(value>=0x8000) {
            if(g.marker_lock)IOLockLock(g.marker_lock);
            static unsigned row=48,length;
            if(value>=0xC000) {
                row=value&0x3f;length=0;
                if(row<48)memset(native_adreno_metal_rows[row],0,sizeof(native_adreno_metal_rows[row]));
                native_adreno_metal_rows_seq=native_adreno_metal_rows_seq+1;
            } else if(row<48) {
                const char pair[2]={char((value>>7)&0x7f),char(value&0x7f)};
                for(unsigned i=0;i<2;++i)if(pair[i] && length<sizeof(native_adreno_metal_rows[row])-1)native_adreno_metal_rows[row][length++]=pair[i];
            }
            if(g.marker_lock)IOLockUnlock(g.marker_lock);
            return kIOReturnUnsupported;
        }
        if(value>=0x7000 && value<0x8000) {
            /* 0x7ffe starts a line in report (GPU7) instead: the Metal bridge's result, after the raw test's line has been read. */
            char logWho[20]={};
            char logCopy[64]={};
            bool shouldLog=false;
            if(g.marker_lock)IOLockLock(g.marker_lock);
            static uint32_t length;
            static char *line=native_adreno_metal_diag.report2;
            static_assert(sizeof(native_adreno_metal_diag.report)==sizeof(native_adreno_metal_diag.report2),"stream lines");
            if(value==0x7fff || value==0x7ffe) {
                line=value==0x7fff?native_adreno_metal_diag.report2:native_adreno_metal_diag.report;
                /* A line from a process other than the render server goes to that process's own row (native_adreno_client_text): the render server
                 * rewrites report2 every ten seconds, so the reason another process's device failed would be gone from it. */
                char who[20]={};
                proc_selfname(who,sizeof who);
                if(value==0x7fff && strncmp(who,UKE_RENDER_SERVER_NAME,sizeof who)) {
                    for(auto &entry:native_adreno_client_text) {
                        if(!entry.name[0]) strlcpy(entry.name,who,sizeof entry.name);
                        if(!strncmp(entry.name,who,sizeof entry.name)) {line=entry.text;break;}
                    }
                }
                memset(line,0,sizeof(native_adreno_metal_diag.report2));length=0;
            }
            else if(value==0x7000) {
                /* The plugin terminates its existing text stream explicitly so
                 * the reason survives a process that exits immediately after it. */
                static unsigned written;
                if(!strncmp(line,"problem",7) && written<128) {
                    proc_selfname(logWho,sizeof logWho);
                    memcpy(logCopy,line,sizeof logCopy);
                    logCopy[sizeof(logCopy)-1]=0;
                    ++written;
                    shouldLog=true;
                }
            }
            else if(value<0x7100 && length<sizeof(native_adreno_metal_diag.report2)-1) {line[length++]=char(value&0xff);line[length]=0;}
            if(g.marker_lock)IOLockUnlock(g.marker_lock);
            if(shouldLog)IOLog("NativeAdreno client: %.19s %.63s\n",logWho,logCopy);
            return kIOReturnUnsupported;
        }
        native_adreno_metal_diag.marks[slot]=value;
        if(value==1) {
            memcpy(native_adreno_metal_diag.starter[2],native_adreno_metal_diag.starter[1],17);
            memcpy(native_adreno_metal_diag.starter[1],native_adreno_metal_diag.starter[0],17);
            proc_selfname(native_adreno_metal_diag.starter[0],17);
        }
        return kIOReturnUnsupported;
    }
    shiftName(native_adreno_metal_diag.opener);
    AGXDeviceUserClient *connection=new AGXDeviceUserClient;
    if(!connection)return kIOReturnNoMemory;
    if(!connection->initWithTask(owningTask,securityID,type,properties)) {
        connection->release();
        __atomic_fetch_add(&native_adreno_metal_diag.bad,1,__ATOMIC_RELAXED);
        return kIOReturnNoResources;
    }
    /* IOService::newUserClient attaches and starts what it creates (a client without a provider chain is also a reason for the sandbox to
     * refuse). Then the two sandbox gates IOServiceOpen would apply afterwards are run here for every opener and logged with the
     * process name and open type, so the boot page shows which processes the sandbox lets reach this class and with which type. */
    unsigned attach_state=0;
    if(provider) {
        const bool attached=connection->attach(provider);
        attach_state=attached?1:2;
        if(attached && !connection->start(provider)) {
            connection->detach(provider);
            attach_state=3;
        }
    }
    native_adreno_metal_diag.attach_status=attach_state;
    const uint32_t macf=uint32_t(mac_iokit_check_open(kauth_cred_get(),connection,type));
    uint32_t resolver=0xfeedfeed;
    if(gIOUCFilterCallbacks && gIOUCFilterCallbacks->io_filter_resolver) {
        io_filter_policy_t policy=0;
        const IOReturn resolved=gIOUCFilterCallbacks->io_filter_resolver(owningTask,connection,type,&policy);
        resolver=uint32_t(resolved);
        if(resolved==kIOReturnSuccess && policy && gIOUCFilterCallbacks->io_filter_release)gIOUCFilterCallbacks->io_filter_release(policy);
    }
    native_adreno_metal_diag.chk_type=type;
    native_adreno_metal_diag.chk_macf=macf;
    native_adreno_metal_diag.chk_res=resolver;
    {
        NativeAdrenoOpenRecord &record=native_adreno_open_log[native_adreno_open_log_count&7];
        proc_selfname(record.name,sizeof(record.name));
        record.type=type;record.macf=macf;record.res=resolver;record.attach=attach_state;record.foreign=type!=NativeAdrenoPluginOpenType;
        native_adreno_open_log_count=native_adreno_open_log_count+1;
    }
    if(type==NativeAdrenoHandoffOpenType) {
        if(owningTask!=kernel_task && (macf || resolver!=uint32_t(kIOReturnSuccess))) {
            connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
            __atomic_fetch_add(&native_adreno_metal_diag.grants,1,__ATOMIC_RELAXED);
        }
        connection->setHandoffOnly();
        *handler=connection;
        return kIOReturnSuccess;
    }
    if(owningTask!=kernel_task && (type==NativeAdrenoGlSurfaceOpenType0 || type==NativeAdrenoGlSurfaceOpenType2)) {
        if(macf || resolver!=uint32_t(kIOReturnSuccess)) {
            connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
            __atomic_fetch_add(&native_adreno_metal_diag.grants,1,__ATOMIC_RELAXED);
        }
        connection->setGlSurfaceOnly(owningTask);
        *handler=connection;
        return kIOReturnSuccess;
    }
    /* Only the Adreno plugin's open (type NativeAdrenoPluginOpenType) is served. The original IOGPU library opens the accelerator with type 1
     * (and an API value in the upper bits) for an IOGPUDeviceUserClient, which this driver is not; refuse it cleanly. */
    auto discardConnection=[&]() {
        if(provider && attach_state==1) {
            connection->stop(provider);
            connection->detach(provider);
        }
        connection->release();
    };
    if(type!=NativeAdrenoPluginOpenType) {
        discardConnection();
        __atomic_fetch_add(&native_adreno_metal_diag.foreign_opens,1,__ATOMIC_RELAXED);
        native_adreno_metal_diag.foreign_type=type;
        return kIOReturnUnsupported;
    }
    /* Every process that runs the Adreno plugin opens with its type: on Apple hardware every Metal process opens the AGX user client, and the
     * original profiles here name no class of this driver for the render server (MACF 1 for the plugin's types at every boot since int-038).
     * The plugin's two open types are granted here, by this driver: the grant is a property of the client object that the kernel's open path
     * (patches/xnu/native-adreno-sandbox-grant.patch) honours in place of the sandbox verdict. The verdict is still taken above and logged.
     * Which processes run the plugin at all is the plugin's allow-list (NativeAdrenoMetal.clients). */
    const bool kernel=owningTask==kernel_task;
    char opener[20]={};
    proc_selfname(opener,sizeof opener);
    if(!kernel && (macf || resolver!=uint32_t(kIOReturnSuccess))) {
        connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);
        __atomic_fetch_add(&native_adreno_metal_diag.grants,1,__ATOMIC_RELAXED);
    }
    /* limit (boot-arg sheng-gpu-metal-opens, default 0 = none) caps the connections granted to each process name. No cap by default: a
     * client that crashed and restarts (iconservicesagent, i-39b429634) must get the GPU again, or it is left without one for the boot. */
    const unsigned cap=limit;
    IOLockLock(g.lock);
    NativeAdrenoClientRecord *record=kernel?nullptr:clientRecord(opener);
    const bool capped=cap && record && record->opens>=cap;
    IOLockUnlock(g.lock);
    IOReturn refusal=kIOReturnSuccess;
    if(capped)refusal=kIOReturnBusy;
    else if(!connection->mount(kernel))refusal=kIOReturnBusy;   /* no address space or queue range */
    if(refusal) {
        discardConnection();
        __atomic_fetch_add(&native_adreno_metal_diag.busy,1,__ATOMIC_RELAXED);
        IOLockLock(g.lock);
        if(record) {record->refused=record->refused+1;record->last_refusal=uint32_t(refusal);}
        IOLockUnlock(g.lock);
        return refusal;
    }
    IOLockLock(g.lock);
    if(record)record->opens=record->opens+1;
    IOLockUnlock(g.lock);
    __atomic_fetch_add(&native_adreno_metal_diag.opens,1,__ATOMIC_RELAXED);
    *handler=connection;
    return kIOReturnSuccess;
}
extern "C" void native_adreno_note_property_read(const char *key)
{
    if(key && !strcmp(key,"MetalPluginName")) {
        proc_selfname(native_adreno_metal_diag.name_reader,17);
        __atomic_fetch_add(&native_adreno_metal_diag.name_reads,1,__ATOMIC_RELAXED);
        char name[20]={};
        proc_selfname(name,sizeof name);
        /* Unlocked: the discovery runs at process start, a lost count is harmless and a row is claimed by its first byte. */
        for(auto &asker:native_adreno_metal_askers) {
            if(!asker.name[0]) {strlcpy(asker.name,name,sizeof asker.name);asker.reads=1;break;}
            if(!strncmp(asker.name,name,sizeof asker.name)) {asker.reads=asker.reads+1;break;}
        }
    }
    shiftName(native_adreno_metal_diag.reader);
    __atomic_fetch_add(&native_adreno_metal_diag.property_reads,1,__ATOMIC_RELAXED);
}
IOReturn NativeAdrenoGpuPublished::newUserClient(task_t owningTask,void *securityID,UInt32 type,
    OSDictionary *properties,IOUserClient **handler)
{
    return native_adreno_new_user_client(this,owningTask,securityID,type,properties,handler,0);
}

static IOReturn checkCpSwitch()
{
    uint32_t kit=0,image[8]={};
    (void)g.context->observeContext(&kit,image);
    native_adreno_cp_image[16]=kit;for(unsigned i=0;i<8;++i)native_adreno_cp_image[i]=image[i];
    NativeAdrenoProcessVm *space=nullptr;
    IOReturn status=g.context->createVm(&space);
    native_adreno_cp_check[0]=uint32_t(status);
    if(status)return status;
    NativeAdrenoSubmitBuffer ib{};
    status=g.context->probeBuffer(space,&ib.handle,&ib.iova,&ib.bytes);
    native_adreno_cp_check[1]=uint32_t(status);
    uint32_t fence=0;
    /* The proof is of the first ring's CP switch, as before there were two rings. */
    g.submit->nextPriority(0);
    if(!status) {
        status=g.submit->submit(space->vm(),&ib,1,0,&fence,&g.clock);
        native_adreno_cp_check[2]=uint32_t(status);
        native_adreno_cp_check[5]=fence;
    }
    g.submit->nextPriority(-1);
    if(!status) {
        status=g.submit->waitAll(&g.clock,2000000);
        native_adreno_cp_check[3]=uint32_t(status);
    }
    uint64_t seen=0;
    if(!status) {
        status=g.context->readTtbr0(&seen);
        native_adreno_cp_check[4]=uint32_t(status);
    }
    if(!status && seen!=space->vm()->ttbr0())status=kIOReturnUnsupported;
    IOReturn freed=g.submit->forgetVm(space->vm(),&g.clock,2000000);
    if(!freed)freed=g.context->destroyVm(space);
    /* Every table operation proves the bank's image (TTBR0 aside): a CP switch that changed another register would fail the next one
     * and poison the kernel table. */
    const IOReturn observed=g.context->observeContext(&kit,image);
    native_adreno_cp_image[17]=kit;for(unsigned i=0;i<8;++i)native_adreno_cp_image[8+i]=image[i];
    if(observed && kit==uint32_t(ArmSmmu4KFault)) {
        uint32_t far[3]={};
        if(!g.context->clearFault(image[7],far)) {
            native_adreno_cp_image[18]=far[0];native_adreno_cp_image[19]=far[1];native_adreno_cp_image[20]=far[2];
            const IOReturn again=g.context->observeContext(&kit,image);
            native_adreno_cp_image[21]=kit|0x100;
            /* The GPU touched an address the probe's table does not map: the switch itself worked. */
            if(!again && !status && !freed)return kIOReturnSuccess;
        }
    }
    if(!status && !freed && observed)status=kIOReturnNotPermitted;
    return status?status:freed;
}
/* The GPU interrupt's side of a preemption switch (GpuPowerProbe.cpp's handler calls it): the CP moved to the other ring, whose
 * write pointer is given again. False when no switch was in flight. */
/* For the boot log: out[0..6] the switch counters (triggers, completed, skipped, faulted, disjoint skips, wptr restores, last us),
 * out[7] the ring the CP runs, out[8] a switch in flight, out[9] CP_CONTEXT_SWITCH_CNTL read now, out[10..15] checkCpSwitch's steps, out[16] why the second ring was given up (0 not; 1 the trigger refused, 2 a switch
 * did not finish, 3 a job there waited too long), out[17] restarts that replayed its jobs, out[18..25] ring 0's then ring 1's record words (rptr, wptr, errno, info). False
 * when preemption is off or the lock is busy. */
extern "C" bool native_adreno_preempt_stats(uint32_t *out)
{
    if(!out)return false;
    for(unsigned i=0;i<6;++i)out[10+i]=native_adreno_cp_check[i];
    if(!g.published || !g.submit || !IOLockTryLock(g.lock))return false;
    NativeAdrenoPreemptStats st{};uint32_t loaded=0,cntl=0,dead=0,rescues=0;bool flight=false;
    const bool on=g.submit->preemptStats(&st,&loaded,&flight,&cntl,&dead,&rescues);
    if(on) {
        /* Read record words while still holding g.lock so teardown/recovery cannot race the reads. */
        for(unsigned r=0;r<2;++r) {
            out[18+r*4]=g.submit->recordWord(r,20);out[19+r*4]=g.submit->recordWord(r,24);
            out[20+r*4]=g.submit->recordWord(r,8);out[21+r*4]=g.submit->recordWord(r,4);
        }
    }
    IOLockUnlock(g.lock);
    if(!on)return false;
    out[0]=st.triggers;out[1]=st.completed;out[2]=st.skipped;out[3]=st.faulted;out[4]=st.disjoint_skips;out[5]=st.restored_wptr;
    out[6]=st.last_us;out[7]=loaded;out[8]=flight;out[9]=cntl;out[16]=dead;out[17]=rescues;
    return true;
}
/* Gap 1 bisection toggle: CP_CONTEXT_SWITCH_YIELD preempt nudge (default ON = 1). */
static volatile uint32_t gPreemptNudgeEnabled=1u;
extern "C" void native_adreno_set_preempt_nudge(bool enabled)
{
    __atomic_store_n(&gPreemptNudgeEnabled,enabled?1u:0u,__ATOMIC_RELEASE);
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return;
    IOLockLock(g.lock);
    g.submit->setPreemptNudge(__atomic_load_n(&gPreemptNudgeEnabled,__ATOMIC_ACQUIRE)!=0u);
    IOLockUnlock(g.lock);
}
extern "C" uint32_t native_adreno_preempt_nudge_enabled(void)
{
    return __atomic_load_n(&gPreemptNudgeEnabled,__ATOMIC_ACQUIRE);
}
/* V1 gpu-ring-budget runtime control & telemetry (default OFF, slice clamped 0..4000 us). */
static volatile uint32_t gRingBudgetEnabled=0u;
static volatile uint32_t gRingBudgetSliceUs=NativeAdrenoSubmit::PreemptMinSliceDefaultUs;
extern "C" void native_adreno_set_ring_budget(bool enabled,uint32_t min_slice_us)
{
    if(min_slice_us>NativeAdrenoSubmit::PreemptMinSliceMaxUs)min_slice_us=NativeAdrenoSubmit::PreemptMinSliceMaxUs;
    __atomic_store_n(&gRingBudgetEnabled,enabled?1u:0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gRingBudgetSliceUs,min_slice_us,__ATOMIC_RELEASE);
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return;
    IOLockLock(g.lock);
    g.submit->setRingBudget(__atomic_load_n(&gRingBudgetEnabled,__ATOMIC_ACQUIRE)!=0u,
                            __atomic_load_n(&gRingBudgetSliceUs,__ATOMIC_ACQUIRE));
    IOLockUnlock(g.lock);
}
extern "C" bool native_adreno_ring_budget_stats(uint32_t out[7])
{
    if(!out)return false;
    out[0]=__atomic_load_n(&gRingBudgetEnabled,__ATOMIC_ACQUIRE);
    out[1]=__atomic_load_n(&gRingBudgetSliceUs,__ATOMIC_ACQUIRE);
    out[2]=out[3]=out[4]=out[5]=out[6]=0u;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return false;
    IOLockLock(g.lock);
    const auto st=g.submit->ringBudgetStats();
    IOLockUnlock(g.lock);
    out[0]=st.budget_enabled;out[1]=st.min_slice_us;
    out[2]=st.high_preempts;out[3]=st.aging_grants;out[4]=st.idle_drains;
    out[5]=st.slice_deferrals;out[6]=st.last_switch_us;
    return true;
}
/* V1 gpu-submit-pack shadow evaluation control & telemetry (default OFF, zero CB semantic change). */
static volatile uint32_t gSubmitPackEnabled=0u;
extern "C" void native_adreno_set_submit_pack(bool enabled)
{
    __atomic_store_n(&gSubmitPackEnabled,enabled?1u:0u,__ATOMIC_RELEASE);
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return;
    IOLockLock(g.lock);
    g.submit->setSubmitPackEnabled(__atomic_load_n(&gSubmitPackEnabled,__ATOMIC_ACQUIRE)!=0u);
    IOLockUnlock(g.lock);
}
extern "C" uint32_t native_adreno_submit_pack_enabled(void)
{
    return __atomic_load_n(&gSubmitPackEnabled,__ATOMIC_ACQUIRE);
}
extern "C" bool native_adreno_submit_pack_stats(uint32_t out[4])
{
    if(!out)return false;
    out[0]=out[1]=out[2]=out[3]=0u;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return false;
    IOLockLock(g.lock);
    const auto &st=g.submit->submitPackStats();
    out[0]=uint32_t(__atomic_load_n(&st.logicalSubmits,__ATOMIC_RELAXED));
    out[1]=uint32_t(__atomic_load_n(&st.physicalSubmits,__ATOMIC_RELAXED));
    out[2]=uint32_t(__atomic_load_n(&st.packableCount,__ATOMIC_RELAXED));
    out[3]=st.reductionPermille();
    IOLockUnlock(g.lock);
    return true;
}
/* The board's submission clock in us, for the logs written outside the submit path (0 before the GPU is published). */
extern "C" uint64_t native_adreno_now_us(void)
{
    return g.published && g.clock.now_us?g.clock.now_us(g.clock.cookie):0;
}
extern "C" bool native_adreno_preempt_irq()
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock || isSuspendBlocked())return false;
    /* The interrupt's handler may run where a thread holds the lock: the switch's completion is taken here when the lock is free,
     * and otherwise by the next submission's or retirement's pass (NativeAdrenoSubmit::driveSwitch completes a switch in flight
     * before it starts another), so nothing waits on the lock from this path. */
    if(!IOLockTryLock(g.lock))return false;
    const bool done=!isSuspendBlocked() && g.submit->preemptIrq();
    IOLockUnlock(g.lock);
    return done;
}
/* For the display's direct scanout (NativeLegacyDisplay): the newest fence handed out and the newest one the CP has written. The compositor
 * submits a frame's swap when its command buffer is scheduled, not when the GPU finished it; a display that reads the surface itself waits
 * for the fences handed out before the swap arrived. False before the GPU is published. */
/* Lock-free fence query for display scanout (NativeGopDisplay) and fast-path WaitFence polling:
 * never contends on g.lock (previously IOLockTryLock failed whenever any client held g.lock,
 * causing display to drop GPU synchronization or spuriously treat frames as unfinished). */
extern "C" bool native_adreno_fences_detail(uint32_t *submitted,uint32_t *retired,uint32_t *detail)
{
    if(detail){detail[0]=detail[1]=detail[2]=0;}
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !submitted || !retired) {
        return false;
    }
    const bool known=g.submit->fenceProgressLockless(submitted,retired,detail);
    if(detail)detail[2]=known?2:3;
    return known;
}
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired)
{
    return native_adreno_fences_detail(submitted,retired,nullptr);
}
extern "C" bool native_adreno_both_rings_fences(uint32_t *r0_sub,uint32_t *r0_hw,uint32_t *r1_sub,uint32_t *r1_hw)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit)return false;
    return g.submit->bothRingsFencesLockFree(r0_sub,r0_hw,r1_sub,r1_hw);
}
extern "C" bool native_adreno_display_fences(uint32_t *submitted,uint32_t *retired)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !submitted || !retired)return false;
    const uint32_t wsFence=__atomic_load_n(&g.wsLastFence,__ATOMIC_ACQUIRE);
    return g.submit->displayFencesLockFree(wsFence,submitted,retired);
}
extern "C" void native_adreno_scanout_released(void)
{
    volatile uint32_t *waiters=native_adreno_scanout_waits+4;
    if(!__atomic_load_n(waiters,__ATOMIC_SEQ_CST) || !g.wake_lock)return;
    IOLockLock(g.wake_lock);
    IOLockWakeup(g.wake_lock,const_cast<uint32_t *>(waiters),false);
    IOLockUnlock(g.wake_lock);
}
extern "C" uint32_t native_adreno_recovery_epoch(void)
{
    return (__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) && g.submit)?g.submit->recoveryEpoch():0u;
}
extern "C" uint64_t native_adreno_scanout_writer(const NativeAdrenoMemory &memory,uint64_t offset,uint64_t bytes)
{
    if(!memory.spanCount())return 0;
    const uint64_t first=memory.spans()[0].physical;
    if(native_adreno_scanout_busy(first))return first;
    if(!g.submit)return 0;
    NativeAdrenoScanoutSurface active[8]{};
    const unsigned n=native_adreno_scanout_keys(active,8u);
    for(unsigned i=0;i<n && i<8u;++i) {
        const auto &k=active[i];
        if(g.submit->scanoutProofCached(k.mapping))continue;
        const uint64_t *ptes=native_adreno_scanout_leaves(k.iova);
        const auto proof=g.submit->auditScanoutPages(k,ptes);
        if(proof==NativeAdrenoScanoutDisjoint || proof==NativeAdrenoScanoutCached)continue;
        if(gScanoutWriterPages.build(k,ptes) &&
           !gScanoutWriterPages.overlaps(memory.spans(),memory.spanCount(),offset,bytes))continue;
        if(native_adreno_scanout_busy(k.first))return k.first;
    }
    return 0;
}
extern "C" bool native_adreno_surface_fences(const NativeAdrenoScanoutSurface *keys,unsigned count,
    uint32_t *issued,uint32_t *retired,uint32_t *status)
{
    if(!keys || !count || count>4u || !issued || !retired || !status)return false;
    *status=5u;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return false;
    if(!IOLockTryLock(g.lock)) {*status=3u;return false;}
    bool ok=false;
    if(!g.submit->preemptDead() && !g.submit->poisoned()) {
        const bool mixed=g.submit->hasPartialImportedAlias();
        const size_t aliases=g.submit->partialImportedAliasPages();
        NativeAdrenoSurfaceFenceInfo sample{};
        uint32_t latest=0;
        for(unsigned i=0;i<count;++i) {
            const auto &k=keys[i];
            if(!k.first || !k.middle || !k.last) {*status=6u;break;}
            const uint64_t *ptes=native_adreno_scanout_leaves(k.iova);
            if(ptes) {
                const auto overlap=g.submit->auditScanoutPages(k,ptes);
                if(overlap!=NativeAdrenoScanoutDisjoint && overlap!=NativeAdrenoScanoutCached) {
                    const unsigned reason=overlap==NativeAdrenoScanoutMixed?4u:(overlap==NativeAdrenoScanoutDifferentExtent?9u:10u);
                    *status=reason|(uint32_t(aliases>0xffffffu?0xffffffu:aliases)<<8);
                    break;
                }
            }
            if(!g.submit->surfaceFenceProgress(k.first,k.middle,k.last,&sample))break;
            if(sample.flags&1u) {*status=7u;break;}
            if(!i) {
                const bool changed=sample.recovery_epoch!=gScanoutRecoveryDrain.epoch;
                const bool check=changed || gScanoutRecoveryDrain.pending;
                if(changed)__atomic_fetch_add(native_adreno_scanout_waits+5,1u,__ATOMIC_RELAXED);
                if(!gScanoutRecoveryDrain.ready(sample.recovery_epoch,sample.global_submitted,sample.global_retired)) {
                    *status=8u;
                    break;
                }
                if(check)__atomic_fetch_add(native_adreno_scanout_waits+6,1u,__ATOMIC_RELAXED);
            }
            if(!i)latest=sample.global_retired;
            for(unsigned ring=0;ring<2u;++ring) {
                const uint32_t f=sample.surf_target[ring];
                if(f && (!latest || NativeAdrenoFenceAfter(f,latest)))latest=f;
            }
            if(i+1u==count) {
                *retired=sample.global_retired;
                *issued=(latest && (!*retired || NativeAdrenoFenceAfter(latest,*retired)))?latest:*retired;
                *status=(sample.global_submitted && (!*issued || NativeAdrenoFenceAfter(sample.global_submitted,*issued)))?2u:1u;
                if(mixed)*status|=0x100u;
                ok=true;
            }
        }
    }
    IOLockUnlock(g.lock);
    return ok;
}
/* Lock order: acquires g.scanout_claim_lock alone, unlocks it, then IOLockTryLock(g.lock) — zero lock nesting inversion. */
extern "C" bool native_adreno_take_scanout_fence(uint32_t surface,uint32_t format,uint32_t width,uint32_t height,
    NativeGpuScanoutFence *fence)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.scanout_claim_lock || !g.lock || !fence)return false;
    const uint64_t nowUs=g.clock.now_us?g.clock.now_us(g.clock.cookie):0ull;
    NativeGpuScanoutFence claim{};
    IOLockLock(g.scanout_claim_lock);
    const bool consumed=gScanoutClaims.take(uint64_t(uintptr_t(current_task())),thread_tid(current_thread()),
                                            nowUs,surface,format,width,height,claim);
    IOLockUnlock(g.scanout_claim_lock);
    if(!consumed || !IOLockTryLock(g.lock))return false;
    const bool valid=g.scanout_clients==1u && claim.fence==g.scanout_latest_fence && scanoutEpochMatchesLocked(claim);
    if(valid)*fence=claim;
    IOLockUnlock(g.lock);
    return valid;
}
/* 0: invalidated, 1: pending (including busy trylock), 2: complete. */
extern "C" unsigned native_adreno_poll_scanout_fence(const NativeGpuScanoutFence *fence)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock || !fence)return 0u;
    if(!IOLockTryLock(g.lock))return 1u;
    bool complete=false;
    const bool valid=g.scanout_clients==1u && scanoutEpochMatchesLocked(*fence) &&
        g.submit->scanoutFenceProgress(fence->fence,fence->ring,complete);
    IOLockUnlock(g.lock);
    return !valid?0u:(complete?2u:1u);
}
static bool displayHoldGpuLost()
{
    return !g.submit || g.submit->poisoned();
}
extern "C" bool native_adreno_display_hold_snapshot(DisplayHoldSnapshot *out,bool watermarkOnly)
{
    if(!out)return false;
    *out=DisplayHoldSnapshot{};
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock || displayHoldGpuLost())return false;
    if(watermarkOnly) {
        out->watermark=g.displayHold.watermark();
        return true;
    }
    IOLockLock(g.lock);
    *out=g.displayHold.snapshot();
    IOLockUnlock(g.lock);
    return true;
}
extern "C" void native_adreno_display_hold_stats(DisplayHoldStats *out)
{
    if(!out)return;
    *out=DisplayHoldStats{};
    out->req=__atomic_load_n(&g.displayHoldReq,__ATOMIC_RELAXED);
    out->ok=__atomic_load_n(&g.displayHoldOk,__ATOMIC_RELAXED);
    out->rej=__atomic_load_n(&g.displayHoldRej,__ATOMIC_RELAXED);
    out->ticketed=__atomic_load_n(&g.displayHoldTicketed,__ATOMIC_RELAXED);
    out->sync=__atomic_load_n(&g.displayHoldSync,__ATOMIC_RELAXED);
    out->lastWatermark=g.displayHold.watermark();
    out->active=__atomic_load_n(&g.displayHold.slotCount,__ATOMIC_RELAXED);
    out->lastRej=__atomic_load_n(&g.displayHoldLastRej,__ATOMIC_RELAXED);
    out->lastRejUid=__atomic_load_n(&g.displayHoldLastRejUid,__ATOMIC_RELAXED);
    out->lastRejOp=__atomic_load_n(&g.displayHoldLastRejOp,__ATOMIC_RELAXED);
    out->lastRejIn=__atomic_load_n(&g.displayHoldLastRejIn,__ATOMIC_RELAXED);
    out->lastRejOut=__atomic_load_n(&g.displayHoldLastRejOut,__ATOMIC_RELAXED);
}
extern "C" IOReturn native_adreno_display_hold_wait(uint64_t watermark,uint32_t timeoutMs,DisplayHoldWaitResult *out)
{
    if(!out || !watermark)return kIOReturnBadArgument;
    *out=DisplayHoldWaitResult{};
    out->watermark=watermark;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock || displayHoldGpuLost()) {
        out->timedOut=true;
        return kIOReturnNotReady;
    }
    AbsoluteTime deadline=0;
    clock_interval_to_deadline(timeoutMs,kMillisecondScale,&deadline);
    IOLockLock(g.lock);
    while(!g.displayHold.drained(watermark) && !displayHoldGpuLost()) {
        if(IOLockSleepDeadline(g.lock,&g.displayHoldWait,deadline,THREAD_UNINT)==THREAD_TIMED_OUT)break;
    }
    const bool lost=displayHoldGpuLost();
    const bool ok=!lost && g.displayHold.drained(watermark);
    out->timedOut=!ok;
    g.displayHold.collectFences(watermark,out->fences,&out->fenceCount);
    IOLockUnlock(g.lock);
    return ok?kIOReturnSuccess:(lost?kIOReturnNotReady:kIOReturnTimeout);
}
/* Called by NativeGopDisplay when a display fence wait times out: logs state and kicks the ring if free. */
extern "C" void native_adreno_suspend_set_paused(bool paused)
{
    if(g.lock)IOLockLock(g.lock);
    __atomic_store_n(&gSuspendPaused,paused?1u:0u,__ATOMIC_SEQ_CST);
    if(paused)wakeReadyWaitersLocked(true);
    if(!paused && g.lock)IOLockWakeup(g.lock,const_cast<uint32_t *>(&gSuspendPaused),false);
    if(g.lock)IOLockUnlock(g.lock);
}
extern "C" void native_adreno_suspend_set_failed(bool failed)
{
    if(g.lock)IOLockLock(g.lock);
    __atomic_store_n(&gSuspendFailed,failed?1u:0u,__ATOMIC_SEQ_CST);
    if(failed)wakeReadyWaitersLocked(true);
    if(failed && g.lock)IOLockWakeup(g.lock,const_cast<uint32_t *>(&gSuspendPaused),false);
    if(g.lock)IOLockUnlock(g.lock);
}
extern "C" uint32_t native_adreno_suspend_pending_count(void)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return 0u;
    IOLockLock(g.lock);
    const uint32_t pending=static_cast<uint32_t>(g.submit->outstanding());
    IOLockUnlock(g.lock);
    return pending;
}
extern "C" void native_adreno_suspend_set_hangcheck_paused(bool paused)
{
    __atomic_store_n(&gHangcheckPaused,paused?1u:0u,__ATOMIC_SEQ_CST);
}
extern "C" bool native_adreno_suspend_wait_hangcheck_idle(uint32_t timeoutUs)
{
    const uint64_t start=g.clock.now_us?g.clock.now_us(g.clock.cookie):0ull;
    const uint32_t maxPolls=(timeoutUs/100u)+1u;
    uint32_t polls=0u;
    while(__atomic_load_n(&gHangcheckInTick,__ATOMIC_SEQ_CST)!=0u) {
        if(g.clock.now_us) {
            if((g.clock.now_us(g.clock.cookie)-start)>=timeoutUs)return false;
        } else if(++polls>=maxPolls) {
            return false;
        }
        IODelay(100);
    }
    return true;
}
extern "C" void native_adreno_suspend_set_timers_paused(bool paused)
{
    __atomic_store_n(&gHangcheckPaused,paused?1u:0u,__ATOMIC_SEQ_CST);
    __atomic_store_n(&gMailboxPaused,paused?1u:0u,__ATOMIC_SEQ_CST);
    if(!paused && g.lock) {
        IOLockLock(g.lock);
        IOLockWakeup(g.lock,&gMailboxWait,false);
        IOLockUnlock(g.lock);
    }
}
extern "C" bool native_adreno_suspend_wait_timers_idle(uint32_t timeoutUs)
{
    const uint64_t start=g.clock.now_us?g.clock.now_us(g.clock.cookie):0ull;
    const uint32_t maxPolls=(timeoutUs/100u)+1u;
    uint32_t polls=0u;
    while(__atomic_load_n(&gHangcheckInTick,__ATOMIC_SEQ_CST)!=0u ||
          __atomic_load_n(&gMailboxInTick,__ATOMIC_SEQ_CST)!=0u) {
        if(g.clock.now_us) {
            if((g.clock.now_us(g.clock.cookie)-start)>=timeoutUs)return false;
        } else if(++polls>=maxPolls) {
            return false;
        }
        IODelay(100);
    }
    return true;
}
extern "C" bool native_adreno_suspend_is_poisoned(void)
{
    return g.submit && g.submit->poisoned();
}
/* Returns 0 drained, -1 poisoned, -2 timeout. */
extern "C" int native_adreno_suspend_drain(uint32_t timeoutUs,bool *poisonedOut)
{
    if(poisonedOut)*poisonedOut=false;
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return 0;
    if(g.submit->poisoned()) {
        if(poisonedOut)*poisonedOut=true;
        return -1;
    }
    AbsoluteTime deadline=0;
    clock_interval_to_deadline(timeoutUs,kMicrosecondScale,&deadline);
    for(;;) {
        IOLockLock(g.lock);
        if(g.submit->poisoned()) {
            IOLockUnlock(g.lock);
            if(poisonedOut)*poisonedOut=true;
            return -1;
        }
        if(!g.retire_in_flight)(void)g.submit->retireCompleted();
        const size_t pending=g.submit->outstanding();
        const bool retiring=g.retire_in_flight;
        if(pending==0 && !retiring) {
            IOLockUnlock(g.lock);
            native_adreno_fence_page_refresh();
            return 0;
        }
        uint64_t now=mach_absolute_time();
        if(now>=deadline) {
            IOLockUnlock(g.lock);
            return -2;
        }
        if(retiring) {
            (void)waitRetireIdleLockedDeadline(deadline);
            IOLockUnlock(g.lock);
            continue;
        }
        IOLockUnlock(g.lock);
        const uint32_t irqSeq=g.irq_seq?__atomic_load_n(g.irq_seq,__ATOMIC_ACQUIRE):0u;
        if(g.irq_seq && assert_wait_timeout(event_t(const_cast<uint32_t *>(g.irq_seq)),THREAD_UNINT,1000,NSEC_PER_USEC)==THREAD_WAITING) {
            if(__atomic_load_n(g.irq_seq,__ATOMIC_ACQUIRE)!=irqSeq)clear_wait(current_thread(),THREAD_AWAKENED);
            else (void)thread_block(THREAD_CONTINUE_NULL);
        } else {
            IODelay(200);
        }
    }
}
extern "C" IOReturn native_adreno_suspend_reset_after_cold_restart(uint32_t completed)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || !g.lock)return kIOReturnNotReady;
    IOLockLock(g.lock);
    waitRetireIdleLocked();
    const IOReturn rc=g.submit->resetAfterColdRestart(completed);
    refreshStatusPageLocked();
    IOLockUnlock(g.lock);
    return rc;
}
extern "C" void native_adreno_fence_timeout(uint32_t fence,uint32_t waitMs)
{
    if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit)return;
    uint32_t submitted=0,retired=0,rings[3]={};
    const bool ok=native_adreno_fences_detail(&submitted,&retired,rings);
    static unsigned logged=0;
    if(logged<16 || (logged%64)==0) {
        IOLog("NativeAdreno: display fence timeout fence=%u wait=%ums ok=%u sub=%u ret=%u r0=%u r1=%u susp=%u\n",
              fence,waitMs,ok?1u:0u,submitted,retired,rings[0],rings[1],isSuspendBlocked()?1u:0u);
    }
    ++logged;
    if(g.lock && IOLockTryLock(g.lock)) {
        (void)native_adreno_suspend_gate::runFenceTimeoutLocked(
            __atomic_load_n(&gSuspendPaused,__ATOMIC_ACQUIRE)!=0u,
            __atomic_load_n(&gSuspendFailed,__ATOMIC_ACQUIRE)!=0u,
            g.retire_in_flight,
            []() { (void)g.submit->retireCompleted(); },
            []() { if(g.ring && !g.ring->poisoned() && g.ring->current())(void)g.ring->kick(); });
        IOLockUnlock(g.lock);
    }
    native_adreno_fence_page_refresh();
}
/* Publishes the service once. Everything passed in must outlive the system (the board probe keeps them in statics) and
 * the VM, submit object and ring must already be attached to the live GPU context. The core must not be open. */
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,NativeAdrenoRing *ring,
    const NativeAdrenoRingClock *clock,const NativeAdrenoTimer *timer,const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits,uint32_t output_bits)
{
    if(g.published || !vm || !submit || !ring || !clock || !clock->now_us)return kIOReturnBadArgument;
    gpuTraceInit();
    unsigned displayStatus=0;
    uint32_t metalStats=0;
    nanoseconds_to_absolutetime(10000000000ull,&g.segReportInterval);
    if(((PE_parse_boot_argn("sm8750-dpu-status",&displayStatus,sizeof displayStatus) ||
         PE_parse_boot_argn("piano-dpu-status",&displayStatus,sizeof displayStatus)) && displayStatus) ||
       (PE_parse_boot_argn("ca-metal-stats",&metalStats,sizeof metalStats) && metalStats))
        g.reportInterval=g.segReportInterval;
    g.lock=IOLockAlloc();
    g.marker_lock=IOLockAlloc();
    g.ubwc_lock=IOLockAlloc();
    g.scanout_claim_lock=IOLockAlloc();
    g.wake_lock=IOLockAlloc();
    gGlSurfaceLock=IOLockAlloc();
    NativeAdrenoGpuPublished *service=new NativeAdrenoGpuPublished;
    if(!g.lock || !g.marker_lock || !g.ubwc_lock || !g.scanout_claim_lock || !g.wake_lock || !gGlSurfaceLock ||
       !service || !service->init() || !service->attach(IOService::getPlatform())) {
        if(service)service->release();
        if(gGlSurfaceLock) {IOLockFree(gGlSurfaceLock);gGlSurfaceLock=nullptr;}
        if(g.wake_lock) {IOLockFree(g.wake_lock);g.wake_lock=nullptr;}
        if(g.scanout_claim_lock) {IOLockFree(g.scanout_claim_lock);g.scanout_claim_lock=nullptr;}
        if(g.ubwc_lock) {IOLockFree(g.ubwc_lock);g.ubwc_lock=nullptr;}
        if(g.marker_lock) {IOLockFree(g.marker_lock);g.marker_lock=nullptr;}
        if(g.lock) {IOLockFree(g.lock);g.lock=nullptr;}
        return kIOReturnNoMemory;
    }
    {
        unsigned wakeArg=1u;
        PE_parse_boot_argn("gpu-fence-wake",&wakeArg,sizeof wakeArg);
        g.wake_by_interrupt=(wakeArg!=0u);
    }
    g.vm=vm;g.submit=submit;g.ring=ring;g.clock=*clock;g.timer=timer;g.info=info;g.input_bits=input_bits;g.output_bits=output_bits;
    /* Per-process address spaces: without table switching every user connection would be refused (createVm needs it). */
    g.context=NativeAdrenoGpuContextObject();
    IOReturn switching=g.context?g.context->enableSwitching():kIOReturnNotReady;
    if(!switching)switching=submit->setTableSwitching(tableMode(),
        [](void *cookie,uint64_t ttbr0)->IOReturn {return static_cast<NativeAdrenoGpuContext *>(cookie)->writeTtbr0(ttbr0);},g.context);
    native_adreno_table_switches[6]=uint32_t(switching);
    if(switching)g.context=nullptr;
    else if(submit->tableMode()==2) {
        /* The CP's switch must reach the bank: one NOP submission on a fresh address space, then the bank's TTBR0 is read back. A
         * switch that did not land falls back to the CPU's. */
        const IOReturn checked=checkCpSwitch();
        native_adreno_cp_aperture[2]=uint32_t(checked);
        if(checked && !submit->outstanding())(void)submit->setTableSwitching(1,
            [](void *cookie,uint64_t ttbr0)->IOReturn {return static_cast<NativeAdrenoGpuContext *>(cookie)->writeTtbr0(ttbr0);},g.context);
    }
    native_adreno_cp_aperture[3]=submit->tableMode();
    if(!gFencePage) {
        IOBufferMemoryDescriptor *fpDesc=IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,kIODirectionInOut,NativeAdrenoCpuPageBytes(),NativeAdrenoCpuPageBytes());
        if(fpDesc) {
            void *bytes=fpDesc->getBytesNoCopy();
            if(bytes) {
                memset(bytes,0,NativeAdrenoCpuPageBytes());
                auto *fp=static_cast<NativeAdrenoAbiFencePage *>(bytes);
                fp->version=NativeAdrenoFencePageVersion;
                fp->retired=0;
                fp->flags=0;
                fp->epoch=1u;
                fp->reserved=0;
                __atomic_store_n(&fp->magic,NativeAdrenoFencePageMagic,__ATOMIC_RELEASE);
                gFencePage=fpDesc;
                __atomic_store_n(&gFencePageWords,fp,__ATOMIC_RELEASE);
            } else {
                fpDesc->release();
            }
        }
    }
    if(!gStatusPage) {
        IOBufferMemoryDescriptor *spDesc=IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,kIODirectionInOut,NativeAdrenoCpuPageBytes(),NativeAdrenoCpuPageBytes());
        if(spDesc) {
            void *bytes=spDesc->getBytesNoCopy();
            if(bytes) {
                memset(bytes,0,NativeAdrenoCpuPageBytes());
                auto *sp=static_cast<NativeAdrenoSharedStatus *>(bytes);
                sp->magic=NativeAdrenoStatusPageMagic;
                sp->version=NativeAdrenoStatusPageVersion;
                sp->seq=0u;
                sp->flags=submit->preemption()?NativeAdrenoStatusFlagPreemption:0u;
                gStatusPage=spDesc;
                __atomic_store_n(&gStatusPageWords,sp,__ATOMIC_RELEASE);
            } else {
                spDesc->release();
            }
        }
    }
    g.service=service;__atomic_store_n(&g.published,true,__ATOMIC_RELEASE);
    native_adreno_fence_page_refresh();
    IOLockLock(g.lock);
    /* Apply any pre-publish sysctl writes after publishing g.published (pairs with release stores in setters). */
    g.submit->setPreemptNudge(__atomic_load_n(&gPreemptNudgeEnabled,__ATOMIC_ACQUIRE)!=0u);
    g.submit->setRingBudget(__atomic_load_n(&gRingBudgetEnabled,__ATOMIC_ACQUIRE)!=0u,
                            __atomic_load_n(&gRingBudgetSliceUs,__ATOMIC_ACQUIRE));
    g.submit->setSubmitPackEnabled(__atomic_load_n(&gSubmitPackEnabled,__ATOMIC_ACQUIRE)!=0u);
    refreshStatusPageLocked();
    IOLockUnlock(g.lock);
    gpuTraceEvent(GpuTraceConfig,0,1,submit->tableMode(),submit->preemption(),input_bits,output_bits,submit->preemptionMode());
#ifdef NATIVE_GPU_BUILD_ID
    const uint64_t build[]={NATIVE_GPU_BUILD_ID};
    native_gpu_trace_record(GpuTraceBuild,0,build,1);
#endif
    {
        thread_t thread=nullptr;
        if(kernel_thread_start(nativeAdrenoHangcheck,nullptr,&thread)==KERN_SUCCESS)thread_deallocate(thread);
    }
    {
        thread_t retireThread=nullptr;
        if(kernel_thread_start(nativeAdrenoRetireWorker,nullptr,&retireThread)==KERN_SUCCESS) {
            thread_deallocate(retireThread);
            __atomic_store_n(&g.retireWorkerArmed,true,__ATOMIC_RELEASE);
            IOLockLock(g.lock);
            refreshStatusPageLocked();
            IOLockUnlock(g.lock);
        }
    }
    service->setName("NativeAdrenoGpu");
    service->registerService();
    return kIOReturnSuccess;
}
static void nativeAdrenoRetireWorker(void *,wait_result_t)
{
    thread_set_thread_name(current_thread(),"muyu-gpu-retire");
    for(;;) {
        if(!__atomic_exchange_n(&g.retirePending,0u,__ATOMIC_ACQ_REL)) {
            if(assert_wait(event_t(&g.retirePending),THREAD_UNINT)==THREAD_WAITING) {
                if(__atomic_load_n(&g.retirePending,__ATOMIC_ACQUIRE)) {
                    clear_wait(current_thread(),THREAD_AWAKENED);
                } else {
                    thread_block(THREAD_CONTINUE_NULL);
                }
            }
            continue;
        }
        if(!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.lock || !g.submit || isSuspendBlocked())continue;
        const bool traceOn=MUYU_GPU_TRACE_ON();
        uint64_t traceKick=0,traceBegin=0;
        if(traceOn) {
            traceKick=__atomic_exchange_n(&g.retireKickAbs,0ull,__ATOMIC_ACQ_REL);
            traceBegin=mach_absolute_time();
        }
        IOLockLock(g.lock);
        waitRetireIdleLocked();
        uint32_t woken=0u;
        if(!isSuspendBlocked() && g.submit && !g.submit->poisoned()) {
            const NativeAdrenoPreemptStats before=g.submit->preemptStats();
            g.submit->setRetireFromIrq(true);
            g.submit->setDeferSubmitAcquire(__atomic_load_n(&g.retireWorkerArmed,__ATOMIC_ACQUIRE) &&
                (g.irq_seq!=nullptr || (__atomic_load_n(&g.interrupts,__ATOMIC_ACQUIRE) && g.wake_by_interrupt)));
            for(;;) {
                if(isSuspendBlocked())break;
                NativeAdrenoSubmit::RetireBatch batch{};
                const IOReturn st=g.submit->beginRetireCompleted(&batch);
                if(batch.inline_retired)
                    native_adreno_retire_unlocked[3]=native_adreno_retire_unlocked[3]+batch.inline_retired;
                if(st || !batch.acquire_count)break;
                g.retire_in_flight=true;
                native_adreno_retire_unlocked[0]=native_adreno_retire_unlocked[0]+1;
                native_adreno_retire_unlocked[1]=native_adreno_retire_unlocked[1]+batch.acquire_count;
                IOLockUnlock(g.lock);
                for(size_t i=0;i<batch.acquire_count;++i) {
                    auto &it=batch.acquires[i];
                    it.status=it.memory->acquireDeviceWrites(it.offset,it.bytes,NativeAdrenoPhaseComplete);
                }
                IOLockLock(g.lock);
                const IOReturn finSt=g.submit->finishRetireCompleted(batch);
                if(finSt!=kIOReturnSuccess) {
                    static uint32_t finErrLogged=0;
                    if(finErrLogged<16u || (finErrLogged&63u)==0u)
                        IOLog("NativeAdreno: finishRetireCompleted err=%#x poisoned=%u reason=%u\n",
                              unsigned(finSt),g.submit->poisoned()?1u:0u,g.submit->poisonReason());
                    ++finErrLogged;
                }
                refreshStatusPageLocked();
                g.retire_in_flight=false;
                IOLockWakeup(g.lock,&g.retire_in_flight,false);
                woken+=wakeReadyWaitersLocked(g.submit->poisoned());
                if(!batch.more)break;
            }
            g.submit->setRetireFromIrq(false);
            refreshStatusPageLocked();
            woken+=wakeReadyWaitersLocked(g.submit->poisoned());
            const NativeAdrenoPreemptStats after=g.submit->preemptStats();
            native_adreno_fence_wake[2]=native_adreno_fence_wake[2]+1;
            native_adreno_fence_wake[3]=native_adreno_fence_wake[3]+woken;
            native_adreno_fence_wake[7]=native_adreno_fence_wake[7]+(after.triggers-before.triggers)+(after.completed-before.completed);
        }
        IOLockUnlock(g.lock);
        native_adreno_fence_page_refresh();
        if(traceOn) {
            const uint64_t endAbs=mach_absolute_time();
            uint64_t irqToWorkNs=0,workNs=0;
            if(traceKick && traceBegin>traceKick)absolutetime_to_nanoseconds(traceBegin-traceKick,&irqToWorkNs);
            if(endAbs>traceBegin)absolutetime_to_nanoseconds(endAbs-traceBegin,&workNs);
            const uint64_t i2wUs=irqToWorkNs/1000ull,wUs=workNs/1000ull;
            MUYU_GPU_TRACE(kErhaiTraceGpuRetireWork,__atomic_load_n(&g.lastSwRetired,__ATOMIC_ACQUIRE),
                           i2wUs>UINT32_MAX?UINT32_MAX:uint32_t(i2wUs),
                           wUs>UINT32_MAX?UINT32_MAX:uint32_t(wUs));
        }
    }
}
static inline void kickRetireWorkerIrq(void)
{
    if(!__atomic_load_n(&g.retireWorkerArmed,__ATOMIC_ACQUIRE) ||
       !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !g.submit || isSuspendBlocked())
        return;
    if(!__atomic_exchange_n(&g.retirePending,1u,__ATOMIC_ACQ_REL)) {
        if(MUYU_GPU_TRACE_ON())
            __atomic_store_n(&g.retireKickAbs,mach_absolute_time(),__ATOMIC_RELEASE);
        thread_wakeup(event_t(&g.retirePending));
    }
}
/* Upstream UniXNU/Adreno740 IRQ entry: unconditionally schedules the completion/retire pass on
 * CP_CACHE_FLUSH_TS (bit 20) | CP_SW (bit 8) without a global-min gate (prevents dual-ring
 * retire-kick deadlock when Ring 1 holds an older pending fence while Ring 0 retires newer work). */
extern "C" void native_adreno_gpu_interrupt(uint32_t status)
{
    native_adreno_fence_wake[0]=native_adreno_fence_wake[0]+1;
    if(status&(1u<<20))native_adreno_fence_wake[1]=native_adreno_fence_wake[1]+1;
    if(!(status&((1u<<20)|(1u<<8))))return;
    __atomic_store_n(&g.interrupts,true,__ATOMIC_RELEASE);
    kickRetireWorkerIrq();
}
extern "C" void native_adreno_irq_retire_kick(void)
{
    kickRetireWorkerIrq();
}
extern "C" uint64_t native_adreno_compositor_submits(void)
{
    return __atomic_load_n(&g.wsSubmitTotal,__ATOMIC_RELAXED);
}
extern "C" uint32_t native_adreno_publish_stats(uint32_t *closed)
{
    if(closed)*closed=g.closed;
    return g.opened;
}
extern "C" IOService *native_adreno_published_service()
{
    return g.service;
}

namespace {
constexpr size_t kUbwcSlots=512;
struct UbwcSlot {
    bool valid=false;
    uint64_t anchorPa=0;
    uint64_t companionPa=0;
    IOMemoryDescriptor *companion=nullptr;
    uint32_t pixelOffset=0;
    uint32_t pixelPitch=0;
    uint32_t flagPitch=0;
    uint32_t totalBytes=0;
    uint64_t seq=0;
};
UbwcSlot gUbwcSlots[kUbwcSlots];
uint64_t gUbwcSeq=0;
constexpr size_t kDpuSeenPas=256;
uint64_t gDpuSeenPas[kDpuSeenPas];
size_t gDpuSeenNext=0;

void noteDpuPaLocked(uint64_t anchor_pa)
{
    if(!anchor_pa)return;
    for(size_t i=0;i<kDpuSeenPas;++i) {
        if(gDpuSeenPas[i]==anchor_pa)return;
    }
    gDpuSeenPas[gDpuSeenNext%kDpuSeenPas]=anchor_pa;
    ++gDpuSeenNext;
}

bool seenDpuPaLocked(uint64_t anchor_pa)
{
    if(!anchor_pa)return false;
    for(size_t i=0;i<kDpuSeenPas;++i) {
        if(gDpuSeenPas[i]==anchor_pa)return true;
    }
    return false;
}

IOReturn ubwcRegisterSlot(uint64_t anchor_pa,IOMemoryDescriptor *companion_md,uint64_t companion_pa,
    uint32_t pixel_offset,uint32_t pixel_pitch,uint32_t flag_pitch,uint32_t total_bytes)
{
    if(!anchor_pa || !g.ubwc_lock)return kIOReturnBadArgument;
    if(!total_bytes || total_bytes<=pixel_offset)return kIOReturnBadArgument;
    if(companion_md && !companion_pa)return kIOReturnBadArgument;
    if(!companion_md && companion_pa)return kIOReturnBadArgument;
    if(companion_md)companion_md->retain();
    IOMemoryDescriptor *displaced=nullptr;
    IOLockLock(g.ubwc_lock);
    size_t target=kUbwcSlots;
    size_t empty=kUbwcSlots;
    size_t oldest=0;
    uint64_t oldestSeq=UINT64_MAX;
    for(size_t i=0;i<kUbwcSlots;++i) {
        if(gUbwcSlots[i].valid) {
            if(gUbwcSlots[i].anchorPa==anchor_pa) {target=i;break;}
            if(gUbwcSlots[i].seq<oldestSeq) {oldestSeq=gUbwcSlots[i].seq;oldest=i;}
        } else if(empty==kUbwcSlots) {
            empty=i;
        }
    }
    if(target==kUbwcSlots)target=(empty<kUbwcSlots)?empty:oldest;
    if(gUbwcSlots[target].valid && gUbwcSlots[target].companion)
        displaced=gUbwcSlots[target].companion;
    gUbwcSlots[target].valid=true;
    gUbwcSlots[target].anchorPa=anchor_pa;
    gUbwcSlots[target].companionPa=companion_pa;
    gUbwcSlots[target].companion=companion_md;
    gUbwcSlots[target].pixelOffset=pixel_offset;
    gUbwcSlots[target].pixelPitch=pixel_pitch;
    gUbwcSlots[target].flagPitch=flag_pitch;
    gUbwcSlots[target].totalBytes=total_bytes;
    gUbwcSlots[target].seq=++gUbwcSeq;
    IOLockUnlock(g.ubwc_lock);
    if(displaced)displaced->release();
    return kIOReturnSuccess;
}
}  // namespace

extern "C" IOReturn native_adreno_ubwc_register_companion(uint64_t anchor_pa,void *companion_md,uint64_t companion_pa,
    uint32_t pixel_offset,uint32_t pixel_pitch,uint32_t flag_pitch,uint32_t total_bytes)
{
    IOMemoryDescriptor *md=OSDynamicCast(IOMemoryDescriptor,static_cast<OSObject *>(companion_md));
    if(!md || !companion_pa)return kIOReturnBadArgument;
    return ubwcRegisterSlot(anchor_pa,md,companion_pa,pixel_offset,pixel_pitch,flag_pitch,total_bytes);
}
extern "C" IOReturn native_adreno_ubwc_register_inplace(uint64_t anchor_pa,
    uint32_t pixel_offset,uint32_t pixel_pitch,uint32_t flag_pitch,uint32_t total_bytes)
{
    return ubwcRegisterSlot(anchor_pa,nullptr,0,pixel_offset,pixel_pitch,flag_pitch,total_bytes);
}
extern "C" void native_adreno_ubwc_forget_pa(uint64_t pa)
{
    if(!pa || !g.ubwc_lock)return;
    constexpr size_t kReleaseBatch=16;
    IOMemoryDescriptor *toRelease[kReleaseBatch];
    size_t scanFrom=0;
    for(;;) {
        size_t releaseCount=0;
        bool batchFull=false;
        IOLockLock(g.ubwc_lock);
        for(size_t i=scanFrom;i<kUbwcSlots;++i) {
            if(!gUbwcSlots[i].valid)continue;
            if(gUbwcSlots[i].anchorPa==pa || (gUbwcSlots[i].companion && gUbwcSlots[i].companionPa==pa)) {
                if(gUbwcSlots[i].companion) {
                    if(releaseCount==kReleaseBatch) {
                        scanFrom=i;
                        batchFull=true;
                        break;
                    }
                    toRelease[releaseCount++]=gUbwcSlots[i].companion;
                }
                gUbwcSlots[i]=UbwcSlot{};
            }
        }
        if(!batchFull) {
            for(size_t i=0;i<kDpuSeenPas;++i) {
                if(gDpuSeenPas[i]==pa)gDpuSeenPas[i]=0;
            }
        }
        IOLockUnlock(g.ubwc_lock);
        for(size_t i=0;i<releaseCount;++i)toRelease[i]->release();
        if(!batchFull)break;
    }
}
extern "C" void native_adreno_dpu_note_pa(uint64_t anchor_pa)
{
    if(!anchor_pa || !g.ubwc_lock)return;
    IOLockLock(g.ubwc_lock);
    noteDpuPaLocked(anchor_pa);
    IOLockUnlock(g.ubwc_lock);
}
extern "C" bool native_adreno_dpu_pa_seen(uint64_t anchor_pa)
{
    if(!anchor_pa || !g.ubwc_lock)return false;
    IOLockLock(g.ubwc_lock);
    const bool seen=seenDpuPaLocked(anchor_pa);
    IOLockUnlock(g.ubwc_lock);
    return seen;
}
extern "C" bool native_adreno_ubwc_lookup(uint64_t anchor_pa,struct MuyuGpuUbwcQuery *out)
{
    if(!out)return false;
    *out=MuyuGpuUbwcQuery{};
    out->anchorPa=anchor_pa;
    if(!anchor_pa || !g.ubwc_lock)return false;
    IOLockLock(g.ubwc_lock);
    noteDpuPaLocked(anchor_pa);
    for(size_t i=0;i<kUbwcSlots;++i) {
        if(gUbwcSlots[i].valid && gUbwcSlots[i].anchorPa==anchor_pa) {
            out->found=true;
            out->companion=gUbwcSlots[i].companion;
            if(gUbwcSlots[i].companion)gUbwcSlots[i].companion->retain();
            out->pixelOffset=gUbwcSlots[i].pixelOffset;
            out->pixelPitch=gUbwcSlots[i].pixelPitch;
            out->flagPitch=gUbwcSlots[i].flagPitch;
            out->totalBytes=gUbwcSlots[i].totalBytes;
            gUbwcSlots[i].seq=++gUbwcSeq;
            break;
        }
    }
    IOLockUnlock(g.ubwc_lock);
    return out->found;
}
