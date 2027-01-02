// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuGpu: macOS 27.3 entry + AGXAccelerator (IOGraphicsFamily IOAccelerator) + NativeGopDisplay fence bridge
// for Xiaomi Pad 7 Pro (muyu, SM8635 cliffs, Adreno 735 / gen7_11_0).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <MuyuConfig.h>
#include <Sm8750PowerContract.h>
#include "DisplayHold.h"
#include "GpuFrame.h"
#include "MuyuFrameDeadline.h"
#include "MuyuGpuTurnipBridge.h"
#include "../core/GpuUserClient.h"
#if __has_include("MuyuGpuScanoutSync.h")
#include "MuyuGpuScanoutSync.h"
#else
#include "../../../common/include/MuyuGpuScanoutSync.h"
#endif
#include "MuyuGpuUbwc.h"
#include "NativeAdrenoMailbox.h"
#include "NativeAdrenoScanoutSync.h"
#include "NativeScanoutClaims.h"
#include "../MuyuGpuFrameTrace.h"
#include "../include/PianoExtraRamKernel.h"
#include "../include/PianoExtraRamSysctl.h"

ErhaiTraceRing gMuyuGpuTrace = {0, 32768u, 0, nullptr};  // 32768 * 24 B = 768 KiB; allocated lazily on first enable
static struct sysctl_oid gMuyuGpuTraceOids[2];
static bool gMuyuGpuTraceRegistered = false;
static struct sysctl_oid gMuyuGpuMailboxOid;
static struct sysctl_oid gMuyuGpuMailboxCallsOid;
static struct sysctl_oid gMuyuGpuMailboxMaxLatOid;
static struct sysctl_oid gMuyuGpuTurboBusyOid;
static struct sysctl_oid gMuyuGpuMaxMhzOid;
static volatile uint32_t gMuyuGpuMaxMhz = 0u;
static struct sysctl_oid gMuyuGpuIdleModeOid;
static struct sysctl_oid gMuyuGpuIdleDdrOid;
static struct sysctl_oid gMuyuGpuLlccModeOid;
static struct sysctl_oid gMuyuGpuLlccStatusOid;
static struct sysctl_oid gMuyuGpuFrameDcvsOid;
static struct sysctl_oid gMuyuGpuFrameDcvsHitsOid;
static struct sysctl_oid gMuyuGpuTurnipFrameDcvsHitsOid;
static struct sysctl_oid gMuyuGpuTurnipDescribeOid;
static struct sysctl_oid gMuyuGpuTurnipPreemptStatsOid;
static struct sysctl_oid gMuyuGpuLastCpFaultOid;
static struct sysctl_oid gMuyuGpuTurnipPinStatsOid;
static struct sysctl_oid gMuyuGpuRingBudgetOid;
static struct sysctl_oid gMuyuGpuRingBudgetSliceOid;
static struct sysctl_oid gMuyuGpuRingBudgetDeferOid;
static struct sysctl_oid gMuyuGpuSubmitPackOid;
static struct sysctl_oid gMuyuGpuSubmitPackPctOid;
static struct sysctl_oid gMuyuGpuPreemptNudgeOid;
static struct sysctl_oid gMuyuGpuSuspendStatsOid;
static struct sysctl_oid gMuyuGpuGxMhzOid;
static struct sysctl_oid gMuyuGpuExtraRamOid;
static pianoxram::KernelPool gMuyuGpuExtraRam;
static bool gMuyuGpuMailboxRegistered = false;
static IOService *gMuyuGpuPmService = nullptr;
static thread_call_t gMuyuGpuPmCall = nullptr;
static volatile unsigned long gMuyuGpuPmTarget = sm8750power::kOn;
static bool gMuyuGpuPmJoined = false;
static constexpr IOReturn kMuyuGpuPmBudgetUs = 5u * 1000u * 1000u;
static int muyuGpuTraceControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    return erhaiTraceControl(&gMuyuGpuTrace, oid, req);
}
static int muyuGpuTraceRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return erhaiTraceRead(&gMuyuGpuTrace, req);
}

extern "C" {
extern uint64_t gPhysBase, gPhysSize;
volatile uint32_t muyu_gpu_thermal_cap_level = 0;
volatile uint32_t muyu_gpu_cpu_thermal_stage = 0;
void proc_selfname(char *buf, int size);
void sheng_gpu_power_probe(void);
void muyu_gpu_pm_configure(bool enabled, bool cxMiscEnabled);
int muyu_gpu_pm_stats_string(char *buf, size_t size);
int muyu_gpu_gx_mhz_string(char *buf, size_t size);
int muyu_gpu_pm_suspend(char *logBuf, size_t logSize);
int muyu_gpu_pm_resume(char *logBuf, size_t logSize);
void muyu_gpu_llcc_probe_readonly(void) __attribute__((weak));
extern volatile uint32_t native_gpu_power_stage;
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
bool native_adreno_display_fences(uint32_t *submitted, uint32_t *retired);
uint32_t native_adreno_mailbox_backoff_max_ms(void);
void native_adreno_set_mailbox_backoff_max_ms(uint32_t maxMs);
uint64_t native_adreno_mailbox_calls(void);
uint64_t native_adreno_mailbox_max_lat_us(void);
uint32_t muyu_gpu_turbo_busy_pct(void);
void muyu_gpu_set_turbo_busy_pct(uint32_t pct);
uint32_t muyu_gpu_idle_mode(void);
void muyu_gpu_set_idle_mode(uint32_t mode);
uint32_t muyu_gpu_idle_ddr_level(void);
void muyu_gpu_set_idle_ddr_level(uint32_t level);
uint32_t muyu_gpu_llcc_mode(void);
uint32_t muyu_gpu_frame_dcvs(void);
void muyu_gpu_set_frame_dcvs(uint32_t enabled);
uint64_t muyu_gpu_frame_dcvs_hits(void);
void muyu_gpu_set_deadline_hint(uint64_t remNs, uint64_t workEstNs, uint32_t valid);
void native_adreno_set_preempt_nudge(bool enabled);
uint32_t native_adreno_preempt_nudge_enabled(void);
void native_adreno_set_ring_budget(bool enabled, uint32_t min_slice_us);
bool native_adreno_ring_budget_stats(uint32_t out[7]);
void native_adreno_set_submit_pack(bool enabled);
uint32_t native_adreno_submit_pack_enabled(void);
bool native_adreno_submit_pack_stats(uint32_t out[4]);
void muyu_gpu_limit_fixed_performance(unsigned cap);
void muyu_gpu_set_ceiling_slot(unsigned slot, unsigned maxLevel);
uint32_t muyu_gpu_frame_events(void);
uint64_t native_adreno_compositor_submits(void) __attribute__((weak));
void native_adreno_fence_timeout(uint32_t fence, uint32_t waitMs);
void native_gpu_note_input_event(void);
void native_gpu_note_fence_deadline(uint32_t fence, uint64_t deadlineAbs, uint32_t flags);
volatile uint32_t *native_gpu_display_irq(void);
bool native_adreno_display_hold_snapshot(DisplayHoldSnapshot *out, bool watermarkOnly);
IOReturn native_adreno_display_hold_wait(uint64_t watermark, uint32_t timeoutMs, DisplayHoldWaitResult *out);
void native_adreno_display_hold_stats(DisplayHoldStats *out);
bool native_adreno_take_scanout_fence(uint32_t surface, uint32_t format, uint32_t width, uint32_t height,
                                      NativeGpuScanoutFence *fence);
unsigned native_adreno_poll_scanout_fence(const NativeGpuScanoutFence *fence);
IOReturn native_adreno_new_user_client(IOService *provider, task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler, unsigned limit);
void native_adreno_note_property_read(const char *key);

// Runtime bridge globals and link stubs still referenced by GpuPowerProbe.cpp, NativeAdrenoMemory.cpp, and NativeAdrenoPublish.cpp.
char boot_progress_ext[8][48];
char boot_progress_ext_wide[2][112];
int boot_latency_enabled(void) { return 0; }
void boot_latency_start(void) {}
void boot_latency_record(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {}
unsigned int native_pmap_user_mappings(ppnum_t, void **, uint64_t *, char *) { return 0; }
volatile uint32_t native_hid_input_events[8] = {};

// Optional iPadOS GOP scanout handoff hooks referenced by NativeAdrenoPublish.cpp (exact C ABI signatures).
IOReturn native_gop_handoff_call(uint32_t, task_t, const void *, size_t, void *, size_t) __attribute__((weak));
IOReturn native_gop_handoff_call(uint32_t, task_t, const void *, size_t, void *, size_t) { return kIOReturnUnsupported; }
IOMemoryDescriptor *native_gop_handoff_memory(void) __attribute__((weak));
IOMemoryDescriptor *native_gop_handoff_memory(void) { return nullptr; }
int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t) __attribute__((weak));
int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t) { return -1; }

}

namespace {

unsigned bootArg(const char *name, unsigned fallback)
{
    unsigned value = fallback;
    PE_parse_boot_argn(name, &value, sizeof value);
    return value;
}

static uint64_t uptimeMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

// Both services are boot-resident. Keep one retained reference, retry late matches.
static IOService *gThermal;
static IOLock *gBridgeLock;
static const OSSymbol *gBusVoteSym;

static IOService *thermalService()
{
    IOService *service = __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE);
    if (service)
        return service;
    auto *match = IOService::serviceMatching("MuyuThermal");
    if (!match)
        return nullptr;
    auto *found = IOService::copyMatchingService(match);
    match->release();
    if (found && __atomic_compare_exchange_n(&gThermal, &service, found, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return found;
    OSSafeReleaseNULL(found);
    return __atomic_load_n(&gThermal, __ATOMIC_ACQUIRE);
}

static bool hostBusVoteEnabled()
{
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        unsigned arg = 0u;
        const bool has = PE_parse_boot_argn("muyu-gpu-host-bus-vote", &arg, sizeof arg);
        v = muyuGpuDefaultHostBusVote(has, arg) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v != 0;
}

}  // namespace

extern "C" bool muyu_gpu_host_bus_vote(bool active, uint64_t avg_kbps, uint64_t peak_kbps, bool llcc_needed)
{
    if (!hostBusVoteEnabled())
        return false;
    IOService *thermal = thermalService();
    if (!thermal || thermal->isInactive())
        return false;
    const OSSymbol *sym = __atomic_load_n(&gBusVoteSym, __ATOMIC_ACQUIRE);
    if (!sym) {
        const OSSymbol *created = OSSymbol::withCStringNoCopy("muyu-bus-vote");
        if (!created)
            return false;
        if (__atomic_compare_exchange_n(&gBusVoteSym, &sym, created, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            sym = created;
        else
            created->release();
    }
    constexpr uintptr_t kMuyuBusClientGpu = 1u; /* MUYU_BUS_CLIENT_GPU in MuyuBusArbiter.h */
    const uint64_t eff_avg = active ? avg_kbps : 0ull;
    const uint64_t eff_peak = active ? peak_kbps : 0ull;
    /* Keep host DRV-2 CX/MX rails decoupled from GPU bursts: GMU votes GPU's own rails via GPU RSC. */
    const uintptr_t flags = muyuGpuHostBusVoteFlags(active, llcc_needed, /*decouple_host_rails=*/true);
    return thermal->callPlatformFunction(sym, false,
                                         reinterpret_cast<void *>(kMuyuBusClientGpu),
                                         reinterpret_cast<void *>(uintptr_t(eff_avg)),
                                         reinterpret_cast<void *>(uintptr_t(eff_peak)),
                                         reinterpret_cast<void *>(flags)) == kIOReturnSuccess;
}

namespace {

void progressLoggerThread(void *, wait_result_t)
{
    char prev[8][48] = {};
    char prevWide[2][112] = {};
    uint32_t prevStage = 0;

    IOLock *lock = IOLockAlloc();
    __atomic_store_n(&gBridgeLock, lock, __ATOMIC_RELEASE);
    const uint64_t startMs = uptimeMs();
    const unsigned bootPowerCap = bootArg("sheng-gpu-power-cap", 0u);
    const unsigned lpmCapLevel = bootArg("muyu-gpu-lpm-cap", kMuyuGpuLpmDefaultCapLevel);
    unsigned prevPowerSlotCap = 0xffffffffu;
    bool probed = false;
    for (uint64_t ticks = 0;; ++ticks) {
        const uint64_t elapsedMs = uptimeMs() - startMs;
        uint32_t parked = 0;
        bool lpmActive = false;
        if (auto *thermal = thermalService()) {
            uint64_t submits = muyu_gpu_turnip_enabled()
                ? muyu_gpu_turnip_submits()
                : (native_adreno_compositor_submits ? native_adreno_compositor_submits() : 0ull);
            uint32_t frames = muyu_gpu_frame_events();
            uint32_t previous = __atomic_load_n(&muyu_gpu_thermal_cap_level, __ATOMIC_ACQUIRE);
            uint32_t cap = 0;
            // Keep the last good atomic cap if the exchange fails.
            if (thermal->callPlatformFunction("muyu-thermal-gpu", false, &submits, &cap, &frames, &parked)
                    == kIOReturnSuccess && cap <= 11u)
                // A hot transition pushed during this call must win over a stale poll.
                __atomic_compare_exchange_n(&muyu_gpu_thermal_cap_level, &previous, cap, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            uint32_t prevCpuStage = __atomic_load_n(&muyu_gpu_cpu_thermal_stage, __ATOMIC_ACQUIRE);
            uint32_t cpuStage = 0;
            if (thermal->callPlatformFunction("muyu-thermal-cpu-stage", false, &cpuStage, nullptr, nullptr, nullptr)
                    == kIOReturnSuccess && cpuStage <= 3u)
                __atomic_compare_exchange_n(&muyu_gpu_cpu_thermal_stage, &prevCpuStage, cpuStage, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            if (OSObject *pmObj = thermal->copyProperty("PowerMode")) {
                if (auto *pmNum = OSDynamicCast(OSNumber, pmObj))
                    lpmActive = (pmNum->unsigned32BitValue() == 1u);
                pmObj->release();
            }
        }
        const unsigned powerSlotCap = muyuGpuLpmPowerModeCap(lpmActive, lpmCapLevel, bootPowerCap);
        if (powerSlotCap != prevPowerSlotCap) {
            prevPowerSlotCap = powerSlotCap;
            muyu_gpu_set_ceiling_slot(1u, powerSlotCap);
        }
        const unsigned current = __atomic_load_n(&muyu_gpu_thermal_cap_level, __ATOMIC_ACQUIRE);
        if (muyu_gpu_turnip_enabled()) {
            muyu_gpu_turnip_set_ceiling_slot(0, current);
            muyu_gpu_turnip_set_cpu_thermal_stage(__atomic_load_n(&muyu_gpu_cpu_thermal_stage, __ATOMIC_ACQUIRE));
        } else {
            muyu_gpu_limit_fixed_performance(current);
        }
        /* Skip unused 100 ms legacy work-interval deadline poll in Turnip mode (Turnip uses GpuFrame). */
        if (!muyu_gpu_turnip_enabled() && muyu_gpu_frame_dcvs()) {
            if (auto *thermal = thermalService()) {
                MuyuFrameDeadlineSnapshot dlSnap{};
                if (thermal->callPlatformFunction("muyu-thermal-deadline-snapshot", false, &dlSnap, nullptr, nullptr, nullptr)
                        == kIOReturnSuccess) {
                    muyu_gpu_set_deadline_hint(dlSnap.wiRemainingNs, dlSnap.wiWorkEstNs, dlSnap.valid);
                }
            }
        }
        if (!probed && elapsedMs >= 6000ull && muyu_gpu_llcc_probe_readonly) {
            probed = true;
            muyu_gpu_llcc_probe_readonly();
        }
        if (elapsedMs < 30000ull || (ticks % 5u) == 0u) {
            const uint32_t stage = native_gpu_power_stage;
            if (stage != prevStage) {
                IOLog("MuyuGpu: stage 0x%x -> 0x%x\n", prevStage, stage);
                prevStage = stage;
            }
            for (unsigned r = 0; r < 8; ++r) {
                char cur[48];
                memcpy(cur, boot_progress_ext[r], sizeof cur);
                cur[sizeof(cur) - 1] = '\0';
                if (cur[0] && strncmp(cur, prev[r], sizeof cur) != 0) {
                    memcpy(prev[r], cur, sizeof cur);
                    IOLog("MuyuGpu: [%u] %s\n", r, cur);
                }
            }
            for (unsigned r = 0; r < 2; ++r) {
                char cur[112];
                memcpy(cur, boot_progress_ext_wide[r], sizeof cur);
                cur[sizeof(cur) - 1] = '\0';
                if (cur[0] && strncmp(cur, prevWide[r], sizeof cur) != 0) {
                    memcpy(prevWide[r], cur, sizeof cur);
                    IOLog("MuyuGpu: [W%u] %s\n", r, cur);
                }
            }
        }

        const unsigned delay = parked && !current ? 1000 : 100;
        if (lock) {
            uint64_t ticksToSleep;
            nanoseconds_to_absolutetime(delay * 1000000ull, &ticksToSleep);
            IOLockLock(lock);
            if (current == __atomic_load_n(&muyu_gpu_thermal_cap_level, __ATOMIC_ACQUIRE))
                IOLockSleepDeadline(lock, &gBridgeLock, mach_absolute_time() + ticksToSleep, THREAD_UNINT);
            IOLockUnlock(lock);
        } else IOSleep(100); // no-poll-exempt: fallback when IOLockAlloc failed
    }
}

static void muyuGpuRunPm(unsigned long target)
{
    char line[220] = {};
    if (target == sm8750power::kOff) {
        const int rc = muyu_gpu_pm_suspend(line, sizeof line);
        if (line[0])
            IOLog("%s", line);
        if (rc != 0) {
            // Never let s2idle collapse CX/MX/BCMs while Adreno 735 stayed live after suspend abort.
            char why[64];
            snprintf(why, sizeof why, "gpu suspend aborted (rc=%d)", rc);
            const IOReturn cancelRet = sm8750power::cancelSystemSleep("MuyuGpu", why);
            IOLog("MuyuGpu: suspend rc=%d -> cancelSystemSleep(%s) = %#x\n",
                  rc, why, unsigned(cancelRet));
        }
    } else {
        (void)muyu_gpu_pm_resume(line, sizeof line);
        if (line[0])
            IOLog("%s", line);
    }
}

static void muyuGpuPmWork(thread_call_param_t, thread_call_param_t)
{
    const unsigned long target = __atomic_load_n(&gMuyuGpuPmTarget, __ATOMIC_ACQUIRE);
    muyuGpuRunPm(target);
    if (IOService *svc = __atomic_load_n(&gMuyuGpuPmService, __ATOMIC_ACQUIRE))
        svc->acknowledgeSetPowerState();
}

} // namespace

// ---- MuyuGpu starter & NativeGopDisplay fence bridge ----

class MuyuGpu : public IOService {
    OSDeclareDefaultStructors(MuyuGpu)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long state, IOService *whatDevice) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4) override;
};

OSDefineMetaClassAndStructors(MuyuGpu, IOService)

bool MuyuGpu::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    if (!gMuyuGpuTraceRegistered) {
        erhaiTraceRegister(gMuyuGpuTraceOids, "erhai_trace_gpu_on", "erhai_trace_gpu", muyuGpuTraceControl, muyuGpuTraceRead);
        gMuyuGpuTraceRegistered = true;
    }
    if (!gMuyuGpuMailboxRegistered) {
        bzero(&gMuyuGpuMailboxOid, sizeof gMuyuGpuMailboxOid);
        gMuyuGpuMailboxOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuMailboxOid.oid_number = OID_AUTO;
        gMuyuGpuMailboxOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuMailboxOid.oid_name = "muyu_gpu_mailbox_backoff_max_ms";
        gMuyuGpuMailboxOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(native_adreno_mailbox_backoff_max_ms());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 1)
                return EINVAL;
            // Worst-case additional wake latency equals max_ms (clamped to 1..64 ms; A/B: 1, 4, 16, 64 ms).
            native_adreno_set_mailbox_backoff_max_ms(native_adreno_mailbox::clampBackoffMaxMs(value));
            return 0;
        };
        gMuyuGpuMailboxOid.oid_fmt = "I";
        gMuyuGpuMailboxOid.oid_descr = "GPU mailbox idle backoff ceiling in ms (1=legacy, 2..64=adaptive, default 64; worst-case added latency=max_ms)";
        gMuyuGpuMailboxOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuMailboxOid);

        bzero(&gMuyuGpuMailboxCallsOid, sizeof gMuyuGpuMailboxCallsOid);
        gMuyuGpuMailboxCallsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuMailboxCallsOid.oid_number = OID_AUTO;
        gMuyuGpuMailboxCallsOid.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuMailboxCallsOid.oid_name = "muyu_gpu_mailbox_calls";
        gMuyuGpuMailboxCallsOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            uint64_t value = native_adreno_mailbox_calls();
            return SYSCTL_OUT(req, &value, sizeof value);
        };
        gMuyuGpuMailboxCallsOid.oid_fmt = "Q";
        gMuyuGpuMailboxCallsOid.oid_descr = "Total GPU mailbox requests handled (mb_calls)";
        gMuyuGpuMailboxCallsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuMailboxCallsOid);

        bzero(&gMuyuGpuMailboxMaxLatOid, sizeof gMuyuGpuMailboxMaxLatOid);
        gMuyuGpuMailboxMaxLatOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuMailboxMaxLatOid.oid_number = OID_AUTO;
        gMuyuGpuMailboxMaxLatOid.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuMailboxMaxLatOid.oid_name = "muyu_gpu_mailbox_max_lat_us";
        gMuyuGpuMailboxMaxLatOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            uint64_t value = native_adreno_mailbox_max_lat_us();
            return SYSCTL_OUT(req, &value, sizeof value);
        };
        gMuyuGpuMailboxMaxLatOid.oid_fmt = "Q";
        gMuyuGpuMailboxMaxLatOid.oid_descr = "Max observed in-kernel mailbox request handling latency in us (request observed to reply published)";
        gMuyuGpuMailboxMaxLatOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuMailboxMaxLatOid);

        bzero(&gMuyuGpuTurboBusyOid, sizeof gMuyuGpuTurboBusyOid);
        gMuyuGpuTurboBusyOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuTurboBusyOid.oid_number = OID_AUTO;
        gMuyuGpuTurboBusyOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuTurboBusyOid.oid_name = "muyu_gpu_turbo_busy_pct";
        gMuyuGpuTurboBusyOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(muyu_gpu_turbo_busy_pct());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 30 || value > 95)
                return EINVAL;
            muyu_gpu_set_turbo_busy_pct(uint32_t(value));
            return 0;
        };
        gMuyuGpuTurboBusyOid.oid_fmt = "I";
        gMuyuGpuTurboBusyOid.oid_descr = "GPU DCVS busy% threshold to enter L10/L11 turbo (30..95, default 30)";
        gMuyuGpuTurboBusyOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuTurboBusyOid);

        bzero(&gMuyuGpuMaxMhzOid, sizeof gMuyuGpuMaxMhzOid);
        gMuyuGpuMaxMhzOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuMaxMhzOid.oid_number = OID_AUTO;
        gMuyuGpuMaxMhzOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuMaxMhzOid.oid_name = "muyu_gpu_max_mhz";
        gMuyuGpuMaxMhzOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(__atomic_load_n(&gMuyuGpuMaxMhz, __ATOMIC_ACQUIRE));
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0)
                return EINVAL;
            const uint32_t mhz = uint32_t(value);
            __atomic_store_n(&gMuyuGpuMaxMhz, mhz, __ATOMIC_RELEASE);
            muyu_gpu_set_ceiling_slot(2u, muyuGpuMaxMhzToLevel(mhz));
            return 0;
        };
        gMuyuGpuMaxMhzOid.oid_fmt = "I";
        gMuyuGpuMaxMhzOid.oid_descr = "User GPU frequency ceiling in MHz (0=uncapped, >0=max OPP MHz on slot 2)";
        gMuyuGpuMaxMhzOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuMaxMhzOid);

        bzero(&gMuyuGpuIdleModeOid, sizeof gMuyuGpuIdleModeOid);
        gMuyuGpuIdleModeOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuIdleModeOid.oid_number = OID_AUTO;
        gMuyuGpuIdleModeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuIdleModeOid.oid_name = "muyu_gpu_idle_mode";
        gMuyuGpuIdleModeOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(muyu_gpu_idle_mode());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 2)
                return EINVAL;
            muyu_gpu_set_idle_mode(uint32_t(value));
            return 0;
        };
        gMuyuGpuIdleModeOid.oid_fmt = "I";
        gMuyuGpuIdleModeOid.oid_descr = "GPU idle policy mode (0=default IFPC-only, 1..2=opt-in DDR floor / slumber prep)";
        gMuyuGpuIdleModeOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuIdleModeOid);

        bzero(&gMuyuGpuIdleDdrOid, sizeof gMuyuGpuIdleDdrOid);
        gMuyuGpuIdleDdrOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuIdleDdrOid.oid_number = OID_AUTO;
        gMuyuGpuIdleDdrOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuIdleDdrOid.oid_name = "muyu_gpu_idle_ddr_level";
        gMuyuGpuIdleDdrOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(muyu_gpu_idle_ddr_level());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 6)
                return EINVAL;
            muyu_gpu_set_idle_ddr_level(uint32_t(value));
            return 0;
        };
        gMuyuGpuIdleDdrOid.oid_fmt = "I";
        gMuyuGpuIdleDdrOid.oid_descr = "Minimum GPU HFI BW/DDR index when muyu_gpu_idle_mode >= 1 (0=off, 1..6: 2136718..16500000 KB/s)";
        gMuyuGpuIdleDdrOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuIdleDdrOid);

        bzero(&gMuyuGpuLlccModeOid, sizeof gMuyuGpuLlccModeOid);
        gMuyuGpuLlccModeOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuLlccModeOid.oid_number = OID_AUTO;
        gMuyuGpuLlccModeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuLlccModeOid.oid_name = "muyu_gpu_llcc_mode";
        gMuyuGpuLlccModeOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            int value = int(muyu_gpu_llcc_mode());
            return sysctl_handle_int(oid, &value, 0, req);
        };
        gMuyuGpuLlccModeOid.oid_fmt = "I";
        gMuyuGpuLlccModeOid.oid_descr = "Active SM8635 LLCC v50 mode (0=disabled, 1=activate, 2=ro-probe, 3=v50-init)";
        gMuyuGpuLlccModeOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuLlccModeOid);

        bzero(&gMuyuGpuLlccStatusOid, sizeof gMuyuGpuLlccStatusOid);
        gMuyuGpuLlccStatusOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuLlccStatusOid.oid_number = OID_AUTO;
        gMuyuGpuLlccStatusOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuLlccStatusOid.oid_name = "muyu_gpu_llcc_status";
        gMuyuGpuLlccStatusOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            char buf[256] = {};
            const int n = muyu_gpu_llcc_status_string(buf, sizeof buf);
            const size_t len = (n > 0 && static_cast<size_t>(n) < sizeof buf) ? static_cast<size_t>(n) + 1u : 1u;
            return SYSCTL_OUT(req, buf, len);
        };
        gMuyuGpuLlccStatusOid.oid_fmt = "A";
        gMuyuGpuLlccStatusOid.oid_descr = "Real SM8635 LLCC v50 HW activation status (mode, banks, scid9Ok, gbifOk, wc_llcc, active_scids)";
        gMuyuGpuLlccStatusOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuLlccStatusOid);
        bzero(&gMuyuGpuFrameDcvsOid, sizeof gMuyuGpuFrameDcvsOid);
        gMuyuGpuFrameDcvsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuFrameDcvsOid.oid_number = OID_AUTO;
        gMuyuGpuFrameDcvsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuFrameDcvsOid.oid_name = "muyu_gpu_frame_dcvs";
        gMuyuGpuFrameDcvsOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(muyu_gpu_frame_dcvs());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 1)
                return EINVAL;
            muyu_gpu_set_frame_dcvs(uint32_t(value));
            return 0;
        };
        gMuyuGpuFrameDcvsOid.oid_fmt = "I";
        gMuyuGpuFrameDcvsOid.oid_descr = "V1 gpu-frame-dcvs deadline-aware GPU frequency floor sharing Idea #1 telemetry (0=off, 1=on, default 1)";
        gMuyuGpuFrameDcvsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuFrameDcvsOid);

        bzero(&gMuyuGpuFrameDcvsHitsOid, sizeof gMuyuGpuFrameDcvsHitsOid);
        gMuyuGpuFrameDcvsHitsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuFrameDcvsHitsOid.oid_number = OID_AUTO;
        gMuyuGpuFrameDcvsHitsOid.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuFrameDcvsHitsOid.oid_name = "muyu_gpu_frame_dcvs_hits";
        gMuyuGpuFrameDcvsHitsOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr) return EPERM;
            uint64_t value = muyu_gpu_frame_dcvs_hits();
            return SYSCTL_OUT(req, &value, sizeof value);
        };
        gMuyuGpuFrameDcvsHitsOid.oid_fmt = "Q";
        gMuyuGpuFrameDcvsHitsOid.oid_descr = "Total gpu-frame-dcvs floor activations";
        gMuyuGpuFrameDcvsHitsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuFrameDcvsHitsOid);

        bzero(&gMuyuGpuTurnipFrameDcvsHitsOid, sizeof gMuyuGpuTurnipFrameDcvsHitsOid);
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_number = OID_AUTO;
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_name = "muyu_gpu_turnip_frame_dcvs_hits";
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr) return EPERM;
            uint64_t value = muyu_gpu_turnip_frame_dcvs_hits();
            return SYSCTL_OUT(req, &value, sizeof value);
        };
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_fmt = "Q";
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_descr = "Total TurnipMuyuGpuGovernor frame-DCVS upscale/late-frame wake hits";
        gMuyuGpuTurnipFrameDcvsHitsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuTurnipFrameDcvsHitsOid);

        bzero(&gMuyuGpuTurnipDescribeOid, sizeof gMuyuGpuTurnipDescribeOid);
        gMuyuGpuTurnipDescribeOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuTurnipDescribeOid.oid_number = OID_AUTO;
        gMuyuGpuTurnipDescribeOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuTurnipDescribeOid.oid_name = "muyu_gpu_turnip_describe";
        gMuyuGpuTurnipDescribeOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr) return EPERM;
            constexpr size_t kDescBytes = 4096u;
            GpuDevice *dev = GpuPublished();
            if (!dev) {
                static const char kInactive[] = "turnip not active\n";
                return SYSCTL_OUT(req, kInactive, sizeof kInactive);
            }
            char *buf = static_cast<char *>(IOMallocData(kDescBytes));
            if (!buf) return ENOMEM;
            const size_t baseLen = dev->describe(buf, kDescBytes);
            const size_t len = muyu_gpu_turnip_describe_append_preempt(buf, baseLen, kDescBytes);
            const size_t outLen = len < kDescBytes ? len + 1u : kDescBytes;
            buf[outLen - 1u] = '\0';
            const int err = SYSCTL_OUT(req, buf, outLen);
            IOFreeData(buf, kDescBytes);
            return err;
        };
        gMuyuGpuTurnipDescribeOid.oid_fmt = "A";
        gMuyuGpuTurnipDescribeOid.oid_descr = "Read-only Turnip GpuDevice::describe() status snapshot";
        gMuyuGpuTurnipDescribeOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuTurnipDescribeOid);

        bzero(&gMuyuGpuTurnipPreemptStatsOid, sizeof gMuyuGpuTurnipPreemptStatsOid);
        gMuyuGpuTurnipPreemptStatsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuTurnipPreemptStatsOid.oid_number = OID_AUTO;
        gMuyuGpuTurnipPreemptStatsOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuTurnipPreemptStatsOid.oid_name = "muyu_gpu_turnip_preempt_stats";
        gMuyuGpuTurnipPreemptStatsOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            char buf[256] = {};
            const int n = muyu_gpu_turnip_preempt_stats_string(buf, sizeof buf);
            const size_t len = (n > 0 && static_cast<size_t>(n) < sizeof buf) ? static_cast<size_t>(n) + 1u : 1u;
            return SYSCTL_OUT(req, buf, len);
        };
        gMuyuGpuTurnipPreemptStatsOid.oid_fmt = "A";
        gMuyuGpuTurnipPreemptStatsOid.oid_descr = "Lock-free Turnip A735 dual-ring preemption counters (preempt_sw, ok, hi, ulow, clow, nudge, to, fail)";
        gMuyuGpuTurnipPreemptStatsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuTurnipPreemptStatsOid);

        bzero(&gMuyuGpuLastCpFaultOid, sizeof gMuyuGpuLastCpFaultOid);
        gMuyuGpuLastCpFaultOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuLastCpFaultOid.oid_number = OID_AUTO;
        gMuyuGpuLastCpFaultOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuLastCpFaultOid.oid_name = "muyu_gpu_last_cp_fault";
        gMuyuGpuLastCpFaultOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            char buf[256] = {};
            const int n = muyu_gpu_last_cp_fault_string(buf, sizeof buf);
            const size_t len = (n > 0 && static_cast<size_t>(n) < sizeof buf) ? static_cast<size_t>(n) + 1u : 1u;
            return SYSCTL_OUT(req, buf, len);
        };
        gMuyuGpuLastCpFaultOid.oid_fmt = "A";
        gMuyuGpuLastCpFaultOid.oid_descr = "Boot-persistent lock-free snapshot of the last GPU CP fault-irq (cpi, cpf, prot, ring, preempt_sw)";
        gMuyuGpuLastCpFaultOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuLastCpFaultOid);

        bzero(&gMuyuGpuTurnipPinStatsOid, sizeof gMuyuGpuTurnipPinStatsOid);
        gMuyuGpuTurnipPinStatsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuTurnipPinStatsOid.oid_number = OID_AUTO;
        gMuyuGpuTurnipPinStatsOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuTurnipPinStatsOid.oid_name = "muyu_gpu_turnip_pin_stats";
        gMuyuGpuTurnipPinStatsOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            constexpr size_t kPinStatsBytes = 1024u;
            char *buf = static_cast<char *>(IOMallocData(kPinStatsBytes));
            if (!buf)
                return ENOMEM;
            buf[0] = '\0';
            const int n = muyu_gpu_turnip_pin_stats_string(buf, kPinStatsBytes);
            const size_t len = (n > 0 && static_cast<size_t>(n) < kPinStatsBytes) ? static_cast<size_t>(n) + 1u : 1u;
            const int err = SYSCTL_OUT(req, buf, len);
            IOFreeData(buf, kPinStatsBytes);
            return err;
        };
        gMuyuGpuTurnipPinStatsOid.oid_fmt = "A";
        gMuyuGpuTurnipPinStatsOid.oid_descr = "Lock-free Turnip IOSurface pin identity, phase latency, and SMMU granularity counters";
        gMuyuGpuTurnipPinStatsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuTurnipPinStatsOid);

        bzero(&gMuyuGpuRingBudgetOid, sizeof gMuyuGpuRingBudgetOid);
        gMuyuGpuRingBudgetOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuRingBudgetOid.oid_number = OID_AUTO;
        gMuyuGpuRingBudgetOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuRingBudgetOid.oid_name = "muyu_gpu_ring_budget";
        gMuyuGpuRingBudgetOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            uint32_t st[7] = {};
            (void)native_adreno_ring_budget_stats(st);
            int value = int(st[0]);
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 1)
                return EINVAL;
            native_adreno_set_ring_budget(value != 0, st[1]);
            return 0;
        };
        gMuyuGpuRingBudgetOid.oid_fmt = "I";
        gMuyuGpuRingBudgetOid.oid_descr = "V1 gpu-ring-budget preemption min slice & switch budget telemetry (0=off, 1=on)";
        gMuyuGpuRingBudgetOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuRingBudgetOid);

        bzero(&gMuyuGpuRingBudgetSliceOid, sizeof gMuyuGpuRingBudgetSliceOid);
        gMuyuGpuRingBudgetSliceOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuRingBudgetSliceOid.oid_number = OID_AUTO;
        gMuyuGpuRingBudgetSliceOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuRingBudgetSliceOid.oid_name = "muyu_gpu_ring_budget_slice_us";
        gMuyuGpuRingBudgetSliceOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            uint32_t st[7] = {};
            (void)native_adreno_ring_budget_stats(st);
            int value = int(st[1]);
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 4000)
                return EINVAL;
            native_adreno_set_ring_budget(st[0] != 0u, uint32_t(value));
            return 0;
        };
        gMuyuGpuRingBudgetSliceOid.oid_fmt = "I";
        gMuyuGpuRingBudgetSliceOid.oid_descr = "Ring 1 minimum time slice in us when gpu-ring-budget=1 (0..4000, default 1200)";
        gMuyuGpuRingBudgetSliceOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuRingBudgetSliceOid);

        bzero(&gMuyuGpuRingBudgetDeferOid, sizeof gMuyuGpuRingBudgetDeferOid);
        gMuyuGpuRingBudgetDeferOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuRingBudgetDeferOid.oid_number = OID_AUTO;
        gMuyuGpuRingBudgetDeferOid.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuRingBudgetDeferOid.oid_name = "muyu_gpu_ring_budget_deferrals";
        gMuyuGpuRingBudgetDeferOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr) return EPERM;
            uint32_t st[7] = {};
            (void)native_adreno_ring_budget_stats(st);
            uint64_t value = uint64_t(st[5]);
            return SYSCTL_OUT(req, &value, sizeof value);
        };
        gMuyuGpuRingBudgetDeferOid.oid_fmt = "Q";
        gMuyuGpuRingBudgetDeferOid.oid_descr = "Ring 1 preemption switches deferred by min time slice";
        gMuyuGpuRingBudgetDeferOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuRingBudgetDeferOid);

        bzero(&gMuyuGpuSubmitPackOid, sizeof gMuyuGpuSubmitPackOid);
        gMuyuGpuSubmitPackOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuSubmitPackOid.oid_number = OID_AUTO;
        gMuyuGpuSubmitPackOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuSubmitPackOid.oid_name = "muyu_gpu_submit_pack";
        gMuyuGpuSubmitPackOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(native_adreno_submit_pack_enabled());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 1)
                return EINVAL;
            native_adreno_set_submit_pack(value != 0);
            return 0;
        };
        gMuyuGpuSubmitPackOid.oid_fmt = "I";
        gMuyuGpuSubmitPackOid.oid_descr = "V1 gpu-submit-pack shadow batching evaluation hook (0=off, 1=on; preserves logical CBs)";
        gMuyuGpuSubmitPackOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuSubmitPackOid);

        bzero(&gMuyuGpuSubmitPackPctOid, sizeof gMuyuGpuSubmitPackPctOid);
        gMuyuGpuSubmitPackPctOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuSubmitPackPctOid.oid_number = OID_AUTO;
        gMuyuGpuSubmitPackPctOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuSubmitPackPctOid.oid_name = "muyu_gpu_submit_pack_est_pct";
        gMuyuGpuSubmitPackPctOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr) return EPERM;
            uint32_t st[4] = {};
            (void)native_adreno_submit_pack_stats(st);
            int value = int(st[3] / 10u);
            return SYSCTL_OUT(req, &value, sizeof value);
        };
        gMuyuGpuSubmitPackPctOid.oid_fmt = "I";
        gMuyuGpuSubmitPackPctOid.oid_descr = "Estimated physical submit reduction % observed by gpu-submit-pack shadow hook";
        gMuyuGpuSubmitPackPctOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuSubmitPackPctOid);

        bzero(&gMuyuGpuPreemptNudgeOid, sizeof gMuyuGpuPreemptNudgeOid);
        gMuyuGpuPreemptNudgeOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuPreemptNudgeOid.oid_number = OID_AUTO;
        gMuyuGpuPreemptNudgeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuPreemptNudgeOid.oid_name = "muyu_gpu_preempt_nudge";
        gMuyuGpuPreemptNudgeOid.oid_handler = [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
                return EPERM;
            int value = int(native_adreno_preempt_nudge_enabled());
            const int err = sysctl_handle_int(oid, &value, 0, req);
            if (err || !req->newptr)
                return err;
            if (value < 0 || value > 1)
                return EINVAL;
            native_adreno_set_preempt_nudge(value != 0);
            return 0;
        };
        gMuyuGpuPreemptNudgeOid.oid_fmt = "I";
        gMuyuGpuPreemptNudgeOid.oid_descr = "Gap 1 bisection toggle for CP_CONTEXT_SWITCH_YIELD preempt nudge & hangCheck driveSwitch (0=off, 1=on default)";
        gMuyuGpuPreemptNudgeOid.oid_version = SYSCTL_OID_VERSION;
        native_adreno_set_preempt_nudge(MuyuConfig::get("gpu-preempt-nudge", uint32_t(1)) != 0u);
        sysctl_register_oid(&gMuyuGpuPreemptNudgeOid);

        bzero(&gMuyuGpuSuspendStatsOid, sizeof gMuyuGpuSuspendStatsOid);
        gMuyuGpuSuspendStatsOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuSuspendStatsOid.oid_number = OID_AUTO;
        gMuyuGpuSuspendStatsOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuSuspendStatsOid.oid_name = "muyu_gpu_suspend_stats";
        gMuyuGpuSuspendStatsOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            char buf[512] = {};
            const int n = muyu_gpu_pm_stats_string(buf, sizeof buf);
            const size_t len = (n > 0 && static_cast<size_t>(n) < sizeof buf) ? static_cast<size_t>(n) + 1u : 1u;
            return SYSCTL_OUT(req, buf, len);
        };
        gMuyuGpuSuspendStatsOid.oid_fmt = "A";
        gMuyuGpuSuspendStatsOid.oid_descr = "MuyuGpu IOPM suspend/resume counters (opt-in muyu-gpu-suspend=1)";
        gMuyuGpuSuspendStatsOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuSuspendStatsOid);

        bzero(&gMuyuGpuGxMhzOid, sizeof gMuyuGpuGxMhzOid);
        gMuyuGpuGxMhzOid.oid_parent = &sysctl__machdep_children;
        gMuyuGpuGxMhzOid.oid_number = OID_AUTO;
        gMuyuGpuGxMhzOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gMuyuGpuGxMhzOid.oid_name = "muyu_gpu_gx_mhz";
        gMuyuGpuGxMhzOid.oid_handler = [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
            if (req->newptr)
                return EPERM;
            char buf[160] = {};
            if (!req->oldptr)
                return SYSCTL_OUT(req, buf, sizeof buf);
            const int n = muyu_gpu_gx_mhz_string(buf, sizeof buf);
            const size_t len = (n > 0 && static_cast<size_t>(n) < sizeof buf) ? static_cast<size_t>(n) + 1u : 1u;
            return SYSCTL_OUT(req, buf, len);
        };
        gMuyuGpuGxMhzOid.oid_fmt = "A";
        gMuyuGpuGxMhzOid.oid_descr = "Live post-ACD GX clock MHz via CP_ALWAYS_COUNT (0x08dd/0x031a), vote OPP, and ACD mode/word";
        gMuyuGpuGxMhzOid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gMuyuGpuGxMhzOid);

        bzero(&gMuyuGpuExtraRamOid, sizeof gMuyuGpuExtraRamOid);
        pianoxram::registerSysctl(
            gMuyuGpuExtraRamOid,
            "piano_extra_ram_gpu",
            [](struct sysctl_oid *, void *, int, struct sysctl_req *req) -> int {
                return pianoxram::sysctlRead(gMuyuGpuExtraRam, req);
            });

        gMuyuGpuMailboxRegistered = true;
    }
    // The compatibility stubs above do not measure either diagnostic on this XNU.
    setProperty("MuyuBootLatencyAvailable", false);
    setProperty("MuyuPmapMappingProbeAvailable", false);
#if defined(__aarch64__) && defined(KERNEL)
    {
        uint64_t mmfr0 = 0;
        __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
        const unsigned tgran4 = static_cast<unsigned>((mmfr0 >> 28) & 0xfu);
        const unsigned tgran64 = static_cast<unsigned>((mmfr0 >> 24) & 0xfu);
        const unsigned tgran16 = static_cast<unsigned>((mmfr0 >> 20) & 0xfu);
        setProperty("MuyuTGran4", tgran4, 32);
        setProperty("MuyuTGran16", tgran16, 32);
        setProperty("MuyuTGran64", tgran64, 32);
        IOLog("MuyuGpu: ID_AA64MMFR0_EL1 TGran4=%u TGran16=%u TGran64=%u\n", tgran4, tgran16, tgran64);
    }
#endif
    const unsigned mode = bootArg("sheng-gpu-power", 9);
    const uint32_t xramSlabs = gMuyuGpuExtraRam.start(
        pianoxram::UseGpu, "piano-extra-ram", gPhysBase, gPhysSize);
    if (xramSlabs) {
        IOLog("MuyuGpu: piano-extra-ram enabled: %u slabs (%u MiB) passed CPU self-test\n",
              xramSlabs, xramSlabs * 2u);
    } else if (gMuyuGpuExtraRam.master) {
        IOLog("MuyuGpu: piano-extra-ram=1: 0 slabs reclaimed (check machdep.piano_extra_ram_gpu)\n");
    }
    const bool suspendEnabled = bootArg("muyu-gpu-suspend", 1) == 1u;
    const bool cxMiscEnabled = suspendEnabled && (bootArg("muyu-gpu-suspend-cxmisc", 0) == 1u);
    muyu_gpu_pm_configure(suspendEnabled, cxMiscEnabled);
    registerService();
    if (!mode) {
        IOLog("MuyuGpu: off (sheng-gpu-power=0)\n");
        return true;
    }
    if (suspendEnabled && !gMuyuGpuPmJoined) {
        __atomic_store_n(&gMuyuGpuPmService, this, __ATOMIC_RELEASE);
        gMuyuGpuPmCall = thread_call_allocate_with_options(muyuGpuPmWork, nullptr,
                                                           THREAD_CALL_PRIORITY_KERNEL_HIGH, 0);
        const IOReturn pmr = sm8750power::join(this);
        if (pmr == kIOReturnSuccess) {
            gMuyuGpuPmJoined = true;
            IOLog("MuyuGpu: pm joined (muyu-gpu-suspend=1, cxmisc=%u)\n", cxMiscEnabled ? 1u : 0u);
        } else {
            IOLog("MuyuGpu: pm join failed (%#x), suspend disabled\n", unsigned(pmr));
            PMstop();
            if (gMuyuGpuPmCall) {
                thread_call_free(gMuyuGpuPmCall);
                gMuyuGpuPmCall = nullptr;
            }
            __atomic_store_n(&gMuyuGpuPmService, nullptr, __ATOMIC_RELEASE);
            muyu_gpu_pm_configure(false, false);
        }
    }
    IOLog("MuyuGpu: starting Adreno 735 (SM8635 cliffs, gen7_11_0) bring-up mode=%u\n", mode);
    thread_t logThread = nullptr;
    if (kernel_thread_start(progressLoggerThread, nullptr, &logThread) == KERN_SUCCESS)
        thread_deallocate(logThread);
    else {
        __atomic_store_n(&muyu_gpu_thermal_cap_level, 1u, __ATOMIC_RELEASE);
        IOLog("MuyuGpu: thermal bridge thread unavailable, limiting DCVS to level 1\n");
    }
    sheng_gpu_power_probe();
    return true;
}

void MuyuGpu::stop(IOService *provider)
{
    if (gMuyuGpuPmJoined) {
        gMuyuGpuPmJoined = false;
        __atomic_store_n(&gMuyuGpuPmService, nullptr, __ATOMIC_RELEASE);
        if (gMuyuGpuPmCall) {
            (void)thread_call_cancel_wait(gMuyuGpuPmCall);
            thread_call_free(gMuyuGpuPmCall);
            gMuyuGpuPmCall = nullptr;
        }
        PMstop();
    }
    if (gMuyuGpuTraceRegistered) {
        sysctl_unregister_oid(&gMuyuGpuTraceOids[1]);
        sysctl_unregister_oid(&gMuyuGpuTraceOids[0]);
        gMuyuGpuTraceRegistered = false;
        if (!erhaiTraceDrain(&gMuyuGpuTrace, 1000u))
            IOLog("MuyuGpu: trace stop: writers still active after 1 ms\n");
    }
    if (gMuyuGpuMailboxRegistered) {
        sysctl_unregister_oid(&gMuyuGpuExtraRamOid);
        sysctl_unregister_oid(&gMuyuGpuGxMhzOid);
        sysctl_unregister_oid(&gMuyuGpuSuspendStatsOid);
        sysctl_unregister_oid(&gMuyuGpuPreemptNudgeOid);
        sysctl_unregister_oid(&gMuyuGpuLlccStatusOid);
        sysctl_unregister_oid(&gMuyuGpuLlccModeOid);
        sysctl_unregister_oid(&gMuyuGpuIdleDdrOid);
        sysctl_unregister_oid(&gMuyuGpuIdleModeOid);
        sysctl_unregister_oid(&gMuyuGpuSubmitPackPctOid);
        sysctl_unregister_oid(&gMuyuGpuSubmitPackOid);
        sysctl_unregister_oid(&gMuyuGpuRingBudgetDeferOid);
        sysctl_unregister_oid(&gMuyuGpuRingBudgetSliceOid);
        sysctl_unregister_oid(&gMuyuGpuRingBudgetOid);
        sysctl_unregister_oid(&gMuyuGpuTurnipPinStatsOid);
        sysctl_unregister_oid(&gMuyuGpuLastCpFaultOid);
        sysctl_unregister_oid(&gMuyuGpuTurnipPreemptStatsOid);
        sysctl_unregister_oid(&gMuyuGpuTurnipDescribeOid);
        sysctl_unregister_oid(&gMuyuGpuTurnipFrameDcvsHitsOid);
        sysctl_unregister_oid(&gMuyuGpuFrameDcvsHitsOid);
        sysctl_unregister_oid(&gMuyuGpuFrameDcvsOid);
        sysctl_unregister_oid(&gMuyuGpuMaxMhzOid);
        sysctl_unregister_oid(&gMuyuGpuTurboBusyOid);
        sysctl_unregister_oid(&gMuyuGpuMailboxMaxLatOid);
        sysctl_unregister_oid(&gMuyuGpuMailboxCallsOid);
        sysctl_unregister_oid(&gMuyuGpuMailboxOid);
        gMuyuGpuMailboxRegistered = false;
    }
    IOService::stop(provider);
}

IOReturn MuyuGpu::setPowerState(unsigned long state, IOService *)
{
    if (!gMuyuGpuPmJoined)
        return sm8750power::kAckNow;
    __atomic_store_n(&gMuyuGpuPmTarget, state, __ATOMIC_RELEASE);
    if (gMuyuGpuPmCall) {
        thread_call_enter(gMuyuGpuPmCall);
        return kMuyuGpuPmBudgetUs;
    }
    muyuGpuRunPm(state);
    return sm8750power::kAckNow;
}

IOReturn MuyuGpu::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                       void *param3, void *param4)
{
    if (functionName && (functionName->isEqualTo(kGpuFrameFunction) ||
                         functionName->isEqualTo(kGpuFrameFunctionAlias))) {
        if (!muyu_gpu_turnip_enabled())
            return kIOReturnUnsupported;
        return param1 ? muyu_gpu_frame_wait(static_cast<GpuFrame *>(param1)) : kIOReturnBadArgument;
    }
    if (functionName && functionName->isEqualTo("muyu-thermal-ceiling")) {
        if (!param1) return kIOReturnBadArgument;
        const auto cap = *static_cast<const uint32_t *>(param1);
        if (cap > 11) return kIOReturnBadArgument;
        __atomic_store_n(&muyu_gpu_thermal_cap_level, cap, __ATOMIC_RELEASE);
        if (param2) {
            const uint32_t rawCpuStage = *static_cast<const uint32_t *>(param2);
            const uint32_t cpuStage = rawCpuStage <= 3u ? rawCpuStage : 3u;
            __atomic_store_n(&muyu_gpu_cpu_thermal_stage, cpuStage, __ATOMIC_RELEASE);
            muyu_gpu_turnip_set_cpu_thermal_stage(cpuStage);
        }
        muyu_gpu_set_ceiling_slot(0, cap);
        muyu_gpu_turnip_set_ceiling_slot(0, cap);
        if (IOLock *lock = __atomic_load_n(&gBridgeLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lock);
            IOLockWakeup(lock, &gBridgeLock, true);
            IOLockUnlock(lock);
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo("native-adreno-fences")) {
        if (!param1 || !param2)
            return kIOReturnBadArgument;
        if (param3)
            static_cast<DisplayFenceSignal *>(param3)->sample(native_gpu_display_irq());
        return native_adreno_display_fences(static_cast<uint32_t *>(param1), static_cast<uint32_t *>(param2))
                   ? kIOReturnSuccess
                   : kIOReturnNotReady;
    }
    if (functionName && functionName->isEqualTo("piano-gpu-fence-timeout")) {
        native_adreno_fence_timeout(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param1)),
                                    static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param2)));
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo("piano-gpu-fence-deadline")) {
        const uint32_t fence = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param1));
        const uint64_t deadlineAbs = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param2));
        const uint32_t flags = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param3));
        native_gpu_note_fence_deadline(fence, deadlineAbs, flags);
        muyu_gpu_turnip_note_deadline(fence, deadlineAbs, flags);
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo("piano-perf-input")) {
        native_gpu_note_input_event();
        muyu_gpu_turnip_note_input();
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo("native-adreno-display-hold")) {
        const uintptr_t op = reinterpret_cast<uintptr_t>(param1);
        if (op == 0) {
            auto *snap = static_cast<DisplayHoldSnapshot *>(param2);
            if (!snap)
                return kIOReturnBadArgument;
            return native_adreno_display_hold_snapshot(snap, param3 != nullptr) ? kIOReturnSuccess : kIOReturnNotReady;
        }
        if (op == 1) {
            auto *res = static_cast<DisplayHoldWaitResult *>(param4);
            if (!res)
                return kIOReturnBadArgument;
            return native_adreno_display_hold_wait(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param2)),
                                                   static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param3)), res);
        }
        if (op == 2) {
            auto *stats = static_cast<DisplayHoldStats *>(param2);
            if (!stats)
                return kIOReturnBadArgument;
            native_adreno_display_hold_stats(stats);
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    }
    if (functionName && functionName->isEqualTo("muyu-gpu-ubwc")) {
        auto *q = static_cast<MuyuGpuUbwcQuery *>(param1);
        if (!q)
            return kIOReturnBadArgument;
        return native_adreno_ubwc_lookup(q->anchorPa, q) ? kIOReturnSuccess : kIOReturnNotFound;
    }
    if (functionName && functionName->isEqualTo(kMuyuGpuSurfaceFencesFunction)) {
        auto *q = static_cast<MuyuGpuSurfaceFenceQuery *>(param1);
        if (!q || !q->count || q->count > kMuyuGpuSurfaceMaxKeys)
            return kIOReturnBadArgument;
        NativeAdrenoScanoutSurface keys[kMuyuGpuSurfaceMaxKeys]{};
        for (uint32_t i = 0; i < q->count; ++i) {
            keys[i].first = q->keys[i].firstPa;
            keys[i].middle = q->keys[i].middlePa;
            keys[i].last = q->keys[i].lastPa;
            keys[i].iova = q->keys[i].iova;
            keys[i].pages = q->keys[i].pages;
            keys[i].mapping = q->keys[i].mapping;
        }
        uint32_t issued = 0, retired = 0, status = 0;
        const bool ok = native_adreno_surface_fences(keys, q->count, &issued, &retired, &status);
        q->issued = issued;
        q->retired = retired;
        q->status = status;
        q->recoveryEpoch = native_adreno_recovery_epoch();
        q->ok = ok;
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(kMuyuGpuScanoutClaimFunction)) {
        auto *q = static_cast<MuyuGpuScanoutClaimQuery *>(param1);
        if (!q)
            return kIOReturnBadArgument;
        if (q->op == kMuyuGpuScanoutClaimOpTake) {
            NativeGpuScanoutFence claim{};
            const bool ok = native_adreno_take_scanout_fence(q->surface, q->format, q->width, q->height, &claim);
            q->ok = ok;
            if (ok) {
                q->fence.faults = claim.faults;
                q->fence.suspends = claim.suspends;
                q->fence.fence = claim.fence;
                q->fence.ring = claim.ring;
                q->fence.connection = claim.connection;
            }
            return kIOReturnSuccess;
        }
        if (q->op == kMuyuGpuScanoutClaimOpPoll) {
            NativeGpuScanoutFence claim{
                q->fence.faults, q->fence.suspends, q->fence.fence, q->fence.ring, q->fence.connection};
            q->pollState = native_adreno_poll_scanout_fence(&claim);
            q->ok = q->pollState != kMuyuGpuScanoutClaimInvalid;
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// ---- macOS Metal IOAccelerator (IOGraphicsFamily) ----

class AGXAccelerator : public IOAccelerator {
    OSDeclareDefaultStructors(AGXAccelerator)
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
    OSObject *copyProperty(const OSSymbol *key) const override;
    OSObject *copyProperty(const OSString *key) const override;
    OSObject *copyProperty(const char *key) const override;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAccelerator)

static const char *gMetalPluginName = "NativeAdrenoMetalV2";

bool AGXAccelerator::start(IOService *provider)
{
    if (!IOAccelerator::start(provider))
        return false;
    const bool turnip = muyu_gpu_turnip_enabled();
    const char *pluginName = turnip ? "TurnipMetal" : "NativeAdrenoMetalV2";
    const char *pluginClass = turnip ? "TurnipMetalDevice" : "NativeAdrenoMetalDevice";
    gMetalPluginName = pluginName;
    setProperty("MetalPluginName", pluginName);
    setProperty("MetalPluginClassName", pluginClass);
    const bool glEnabled = bootArg("muyu-gpu-gl", muyuGpuTurnipDefaultGl(turnip)) != 0;
    if (glEnabled)
        setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    setProperty("model", "Adreno 735");
    setProperty("gpu-core-count", 3u, 32u); /* SM8635 Adreno 735 has 3 shader cores (never 6) */
    // Only WindowServer uses XNU's NativeSandboxGrantProcess override; normal Metal clients use standard AGX
    // Seatbelt admission combined with NativeAdrenoPublish's open type filter (0x4147 / 0x4148 / GpuOpenType).
    setProperty("NativeSandboxGrantProcess", "WindowServer");
    registerService();
    IOLog("MuyuGpu: AGXAccelerator started on %s (MetalPluginName %s, class %s, turnip=%u, gl=%u)\n",
          provider->getName(), pluginName, pluginClass, turnip ? 1u : 0u, glEnabled ? 1u : 0u);
    return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                       IOUserClient **handler)
{
    const unsigned limit = bootArg("muyu-gpu-metal-opens", 0);
    const IOReturn status = native_adreno_new_user_client(this, owningTask, securityID, type, properties, handler, limit);
    static unsigned logged = 0;
    if (__atomic_load_n(&logged, __ATOMIC_RELAXED) < 160u &&
        __atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 160u) {
        char name[20] = {};
        proc_selfname(name, sizeof name);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        IOLog("MuyuGpu: %s opens AGXAccelerator type=%#x -> %#x (at %llu ms)\n", name, unsigned(type), status,
              (unsigned long long)(ns / 1000000ull));
    }
    return status;
}

static void notePropertyRead(const char *key)
{
    native_adreno_note_property_read(key);
    static unsigned logged = 0;
    if (key && !strcmp(key, "MetalPluginName") &&
        __atomic_load_n(&logged, __ATOMIC_RELAXED) < 96u &&
        __atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 96u) {
        char name[20] = {};
        proc_selfname(name, sizeof name);
        IOLog("MuyuGpu: %s reads MetalPluginName (%s)\n", name, gMetalPluginName);
    }
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
    notePropertyRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
    notePropertyRead(key ? key->getCStringNoCopy() : nullptr);
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
    notePropertyRead(key);
    return IORegistryEntry::copyProperty(key);
}
