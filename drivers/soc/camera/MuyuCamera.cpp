// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCamera.cpp - IOKit service, Sm8750PowerContract bridge, and ABI v2
// MuyuCameraUserClient for SM8635 (muyu) cameras.
//
// Strictly gated behind opt-in boot-arg `muyu-camera=1` (default `0`).
// When disabled, start() returns cleanly without touching CAMSS MMIO, RPMh votes,
// I2C/CCI buses, or publishing any virtual UVC devices.
// Sensor metadata never admits a live stream. Board resource ownership,
// ID readback and a verified streaming mode are still required.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include <Sm8750PowerContract.h>
#include <Sm8750MmVotes.h>

#include "MuyuCameraABI.h"
#include "MuyuCameraBoard.h"
#include "MuyuCameraCore.h"
#include "MuyuCameraIsp.h"
#include "MuyuCameraProbe.h"
#include "MuyuCameraRing.h"

extern "C" {

struct MuyuCameraInfo {
    uint32_t enabled;
    uint32_t state;
    uint32_t rearProbed;
    uint32_t rearChipId;
    uint32_t frontProbed;
    uint32_t frontChipId;
    uint32_t heldVotesMask;
    uint32_t activeGdscMask;
    uint32_t stuckVotesMask;
    uint32_t stuckGdscMask;
    uint32_t powerUpCount;
    uint32_t sleepCount;
    uint32_t wakeCount;
    uint32_t rollbackCount;
    int32_t  lastError;
    uint32_t failedStepBit;
};

void   muyu_uvc_start(void) __attribute__((weak_import));
void   muyu_uvc_suspend(void) __attribute__((weak_import));
void   muyu_uvc_resume(void) __attribute__((weak_import));

int    muyu_camera_probe(void);
int    muyu_camera_start(uint32_t camIdx);
void   muyu_camera_stop(uint32_t camIdx);
int    muyu_camera_grab_yuy2(uint32_t camIdx, uint8_t *yuy2Dst, uint32_t dstW, uint32_t dstH,
                             uint32_t *lastSeq, uint32_t timeoutMs);
int    muyu_camera_suspend(void);
int    muyu_camera_resume(void);
void   muyu_camera_get_info(MuyuCameraInfo *out);
size_t muyu_camera_report(char *dst, size_t cap);

// Optional platform MM/MM0 vote hooks wired by the main board build.
int muyu_camera_mm_vote(uint32_t voteBit, uint32_t levelOrOn) __attribute__((weak_import));

} // extern "C"

class MuyuCameraUserClient;

namespace {

// The native observation-only collection has no virtual USB controller
// or camera rail provider. Keep those weak references out of that object.
#ifdef MUYU_PERIPHERAL_PROBE_ONLY
constexpr bool kCameraProviders = false;
#else
constexpr bool kCameraProviders = true;
#endif

using muyu_cam::CamState;
using muyu_cam::CameraPowerController;
using muyu_cam::ControlBusKind;
using muyu_cam::ControlBusOps;
using muyu_cam::GdscOps;
using muyu_cam::LiveHardwareOps;
using muyu_cam::LiveRingManager;
using muyu_cam::LiveSessionArbiter;
using muyu_cam::PowerVotesOps;
using muyu_cam::RingStatus;
using muyu_cam::SensorPowerOps;
using muyu_cam::SensorProbeResult;
using muyu_cam::Status;

struct MuyuCameraRuntime {
    bool                  enabled = false;
    bool                  probed = false;
    IOMemoryMap          *camccMap = nullptr;
    volatile uint32_t    *camcc = nullptr;
    CameraPowerController power{};
    SensorProbeResult     probe[muyu_cam::kCamCount]{};
    uint32_t              streamingMask = 0U;
    uint32_t              frameSeq[muyu_cam::kCamCount]{};
    IOLock               *liveLock = nullptr;
    LiveSessionArbiter    liveArbiter{};
    muyu_cam::LiveStartGate startGate{};
    MuyuCameraUserClient *activeClient = nullptr;
};

static MuyuCameraRuntime gCam;

static IOReturn ringStatusToIOReturn(RingStatus st)
{
    switch (st) {
    case RingStatus::kOk:           return kIOReturnSuccess;
    case RingStatus::kBadArg:       return kIOReturnBadArgument;
    case RingStatus::kBusy:         return kIOReturnBusy;
    case RingStatus::kNotOpen:      return kIOReturnNotOpen;
    case RingStatus::kInvalidState: return kIOReturnNotReady;
    case RingStatus::kTimeout:      return kIOReturnTimeout;
    case RingStatus::kAborted:      return kIOReturnAborted;
    case RingStatus::kNoMemory:     return kIOReturnNoMemory;
    case RingStatus::kUnsupported:  return kIOReturnUnsupported;
    case RingStatus::kNotReady:     return kIOReturnNotReady;
    default:                        return kIOReturnError;
    }
}

static uint32_t camccRd32(void *ctx, uint32_t off)
{
    auto *rt = static_cast<MuyuCameraRuntime *>(ctx);
    if (!rt || !rt->camcc || off + 4U > muyu_cam::kCamCcSize) return 0U;
    return rt->camcc[off >> 2];
}

static void camccWr32(void *ctx, uint32_t off, uint32_t val)
{
    auto *rt = static_cast<MuyuCameraRuntime *>(ctx);
    if (!rt || !rt->camcc || off + 4U > muyu_cam::kCamCcSize) return;
    rt->camcc[off >> 2] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void camDelayUs(void *, uint32_t us)
{
    IODelay(us);
}

static int camSetVote(void *, uint32_t voteBit, uint32_t levelOrOn)
{
    if (kCameraProviders && &muyu_camera_mm_vote) {
        return muyu_camera_mm_vote(voteBit, levelOrOn);
    }
    // Fail closed if board vote hook is not wired yet (never silently pretend votes succeeded).
    return -1;
}

static int camStopStreamCb(void *ctx, uint32_t camIdx)
{
    auto *rt = static_cast<MuyuCameraRuntime *>(ctx);
    if (rt && camIdx < muyu_cam::kCamCount) {
        rt->streamingMask &= ~(1U << camIdx);
    }
    return 0;
}

static void camSetResetLowCb(void *, uint32_t) {}
static void camSetMclkCb(void *, uint32_t, bool) {}

// Fail-closed hardware live-stream callbacks: S5KJN1SQ03 / OV32D40 / GT9764 /
// SM8635 CSIPHY/VFE_LITE register init tables are NOT fabricated here.
// 待对照 muyu 实时 FDT/厂商模块核实 before wiring real sensor/DMA streaming.
static int liveHwStartFailClosed(void *, uint32_t, uint32_t, uint32_t *outFailedStep)
{
    if (outFailedStep) *outFailedStep = 1U;
    return -1;
}

static int liveHwStopFailClosed(void *, uint32_t, bool *outCleanOff)
{
    if (outCleanOff) *outCleanOff = true;
    return 0;
}

static int liveHwMoveLensFailClosed(void *, uint32_t)
{
    // GT9764 actuator register sequence: 待对照 muyu 实时 FDT/厂商模块核实.
    return -1;
}

static LiveHardwareOps defaultLiveHwOps()
{
    LiveHardwareOps ops{};
    ops.ctx = &gCam;
    ops.startStream = liveHwStartFailClosed;
    ops.stopStream = liveHwStopFailClosed;
    ops.moveLens = liveHwMoveLensFailClosed;
    return ops;
}

static bool parseEnabledBootArg()
{
    uint32_t enabled = muyu_cam::kBootArgCameraDefault;
    (void)PE_parse_boot_argn(muyu_cam::kBootArgCamera, &enabled, sizeof(enabled));
    return enabled == 1U;
}

static bool mapCamCc()
{
    if (gCam.camcc) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(muyu_cam::kCamCcPa, muyu_cam::kCamCcSize);
    if (!mem) return false;
    gCam.camccMap = mem->map(kIOMapInhibitCache);
    mem->release();
    if (!gCam.camccMap) return false;
    gCam.camcc = reinterpret_cast<volatile uint32_t *>(gCam.camccMap->getVirtualAddress());
    return gCam.camcc != nullptr;
}

static void unmapCamCc()
{
    gCam.camcc = nullptr;
    if (gCam.camccMap) {
        gCam.camccMap->release();
        gCam.camccMap = nullptr;
    }
}

static bool callerAuthorizedForCamera(task_t owningTask, void *securityID)
{
    if (IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess) {
        return true;
    }
    OSObject *ent = IOUserClient::copyClientEntitlement(owningTask, kMuyuCameraClientEntitlement);
    const bool allowed = (ent == kOSBooleanTrue);
    if (ent) ent->release();
    return allowed;
}

} // namespace

// ============================================================================
// MuyuCameraUserClient : IOUserClient (ABI v2 live stream & 3x16 MiB ring)
// ============================================================================
class MuyuCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(MuyuCameraUserClient)
    using super = IOUserClient;

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override
    {
        if (!super::initWithTask(owningTask, securityID, type, properties)) return false;
        owningTask_ = owningTask;
        ring_.reset();
        ringDesc_ = nullptr;
        waitEvent_ = 0U;
        return true;
    }

    bool start(IOService *provider) override
    {
        if (!super::start(provider)) return false;
        // Keep the service lock alive through final client teardown after detach.
        provider->retain();
        service_ = provider;
        return true;
    }

    IOReturn setProperties(OSObject *properties) override
    {
        if (!gCam.liveLock) return kIOReturnNotReady;
        // is_io_registry_entry_set_properties invokes setProperties() on any IORegistryEntry port; bind mutations to owningTask_.
        const task_t caller = current_task();
        IOLockLock(gCam.liveLock);
        const bool callerOk = owningTask_ && caller == owningTask_;
        IOLockUnlock(gCam.liveLock);
        if (!callerOk) return kIOReturnNotPrivileged;
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict || dict->getCount() != 1) return kIOReturnBadArgument;
        OSNumber *hzNum = OSDynamicCast(OSNumber, dict->getObject("AntiBandingHz"));
        if (!hzNum) return kIOReturnBadArgument;
        const uint64_t raw = hzNum->unsigned64BitValue();
        if (raw > 60u) return kIOReturnBadArgument;
        IOLockLock(gCam.liveLock);
        IOReturn rc = kIOReturnNotPrivileged;
        if (owningTask_ && caller == owningTask_) {
            rc = ringStatusToIOReturn(ring_.setAntiBandingHz(static_cast<uint32_t>(raw)));
        }
        IOLockUnlock(gCam.liveLock);
        return rc;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override
    {
        if (!options || !memory || type != kMuyuCameraMemoryRing) {
            return kIOReturnBadArgument;
        }
        *memory = nullptr;
        if (!gCam.liveLock) return kIOReturnNotReady;
        IOLockLock(gCam.liveLock);
        IOBufferMemoryDescriptor *mem = owningTask_ == current_task() ? ringDesc_ : nullptr;
        if (mem) mem->retain();
        IOLockUnlock(gCam.liveLock);
        if (!mem) return kIOReturnNotReady;
        *memory = mem;
        *options = kIOMapReadOnly;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override
    {
        if (!args || !gCam.liveLock) return kIOReturnNotReady;
        IOLockLock(gCam.liveLock);
        const bool allowed = owningTask_ && owningTask_ == current_task();
        IOLockUnlock(gCam.liveLock);
        if (!allowed) return kIOReturnNotPrivileged;
        if (args->structureInputDescriptor || args->structureOutputDescriptor) {
            return kIOReturnBadArgument;
        }

        switch (selector) {
        case kMuyuCameraLiveStart:
            return handleLiveStart(args);
        case kMuyuCameraLiveStop:
            return handleLiveStop(args);
        case kMuyuCameraLiveInfo:
            return handleLiveInfo(args);
        case kMuyuCameraLiveWait:
            return handleLiveWait(args);
        case kMuyuCameraLiveRelease:
            return handleLiveRelease(args);
        case kMuyuCameraLiveLens:
            return handleLiveLens(args);
        default:
            return kIOReturnUnsupported;
        }
    }

    void abortForSuspend()
    {
        if (!gCam.liveLock) return;
        IOLockLock(gCam.liveLock);
        if (ring_.isActive()) {
            const LiveHardwareOps hw = defaultLiveHwOps();
            bool hwClean = false;
            if (gCam.liveArbiter.isOwner(this)) {
                if (hw.stopStream) (void)hw.stopStream(hw.ctx, ring_.sensor(), &hwClean);
                gCam.liveArbiter.release(this);
                if (gCam.activeClient == this) gCam.activeClient = nullptr;
            }
            ring_.stop(hwClean, nullptr);
            ++waitEvent_;
            IOLockWakeup(gCam.liveLock, &waitEvent_, false);
        }
        IOLockUnlock(gCam.liveLock);
    }

    IOReturn clientClose() override
    {
        teardownSession(true);
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }

    void stop(IOService *provider) override
    {
        teardownSession(true);
        super::stop(provider);
    }

    void free() override
    {
        teardownSession(true);
        if (service_) service_->release();
        super::free();
    }

private:
    IOService                *service_ = nullptr;
    task_t                    owningTask_ = nullptr;
    LiveRingManager           ring_{kMuyuCameraSlotBytes};
    IOBufferMemoryDescriptor *ringDesc_ = nullptr;
    uint32_t                  waitEvent_ = 0U;

    IOReturn handleLiveStart(IOExternalMethodArguments *args)
    {
        if (!args->structureInput || args->structureInputSize != sizeof(MuyuCameraLiveStartArgs)) {
            return kIOReturnBadArgument;
        }

        MuyuCameraLiveStartArgs startArgs{};
        memcpy(&startArgs, args->structureInput, sizeof(startArgs));
        if (startArgs.version != kMuyuCameraLiveVersion ||
            !muyu_cam::isValidLiveSensor(startArgs.sensor)) {
            return kIOReturnBadArgument;
        }
        // The identity-only plan contains no verified capture geometry.
        // Refuse here before reserving a client or allocating the 48 MiB ring.
        if (!muyu_cam::kDefaultProbeTableCount) return kIOReturnNotReady;

        // Pre-check one-shot and arbiter state before allocating the 48 MiB shared ring.
        IOLockLock(gCam.liveLock);
        if (ring_.isStartedOnce()) {
            IOLockUnlock(gCam.liveLock);
            return kIOReturnBusy;
        }
        if (gCam.liveArbiter.isOwner(this)) {
            IOLockUnlock(gCam.liveLock);
            return kIOReturnNotReady;
        }
        if (!owningTask_ || gCam.liveArbiter.isBusy() || !gCam.startGate.reserve(this)) {
            IOLockUnlock(gCam.liveLock);
            return kIOReturnBusy;
        }
        IOLockUnlock(gCam.liveLock);

        // Allocate 3x16 MiB shared ring outside gCam.liveLock so allocation never stalls waiters.
        const IOOptionBits ringOpts =
            static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
        IOBufferMemoryDescriptor *newRing = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, ringOpts, kMuyuCameraRingBytes, page_size);
        void *ringBytes = newRing ? newRing->getBytesNoCopy() : nullptr;
        if (ringBytes) bzero(ringBytes, kMuyuCameraRingBytes);

        IOLockLock(gCam.liveLock);
        if (!gCam.startGate.finish(this) || !ringBytes) {
            IOLockUnlock(gCam.liveLock);
            if (newRing) newRing->release();
            return ringBytes ? kIOReturnAborted : kIOReturnNoMemory;
        }
        const LiveHardwareOps hw = defaultLiveHwOps();
        size_t outSz = 0U;
        const RingStatus rc = muyu_cam::dispatchLiveSelector(
            kMuyuCameraLiveStart, &startArgs, sizeof(startArgs),
            nullptr, &outSz, ring_, gCam.liveArbiter, this, hw, mach_absolute_time());
        if (rc == RingStatus::kOk) {
            ringDesc_ = newRing;
            newRing = nullptr;
            gCam.activeClient = this;
        }
        IOLockUnlock(gCam.liveLock);

        if (newRing) newRing->release();
        return ringStatusToIOReturn(rc);
    }

    IOReturn handleLiveStop(IOExternalMethodArguments *args)
    {
        size_t outSz = args->structureOutputSize;
        IOLockLock(gCam.liveLock);
        const LiveHardwareOps hw = defaultLiveHwOps();
        const RingStatus rc = muyu_cam::dispatchLiveSelector(
            kMuyuCameraLiveStop, nullptr, 0U,
            args->structureOutput, args->structureOutput ? &outSz : nullptr,
            ring_, gCam.liveArbiter, this, hw, mach_absolute_time());
        if (rc == RingStatus::kOk) {
            gCam.startGate.cancel(this);
            if (gCam.activeClient == this) gCam.activeClient = nullptr;
        }
        ++waitEvent_;
        IOLockWakeup(gCam.liveLock, &waitEvent_, false);
        IOLockUnlock(gCam.liveLock);
        if (rc == RingStatus::kOk && args->structureOutput) {
            args->structureOutputSize = static_cast<uint32_t>(outSz);
        }
        return ringStatusToIOReturn(rc);
    }

    IOReturn handleLiveInfo(IOExternalMethodArguments *args)
    {
        if (!args->structureOutput || args->structureOutputSize < sizeof(MuyuCameraLiveStatus)) {
            return kIOReturnBadArgument;
        }
        size_t outSz = args->structureOutputSize;
        IOLockLock(gCam.liveLock);
        const LiveHardwareOps hw = defaultLiveHwOps();
        const RingStatus rc = muyu_cam::dispatchLiveSelector(
            kMuyuCameraLiveInfo, nullptr, 0U,
            args->structureOutput, &outSz,
            ring_, gCam.liveArbiter, this, hw, mach_absolute_time());
        IOLockUnlock(gCam.liveLock);
        if (rc == RingStatus::kOk) {
            args->structureOutputSize = static_cast<uint32_t>(outSz);
        }
        return ringStatusToIOReturn(rc);
    }

    IOReturn handleLiveWait(IOExternalMethodArguments *args)
    {
        if (!args->structureOutput || args->structureOutputSize < sizeof(MuyuCameraLiveFrame)) {
            return kIOReturnBadArgument;
        }
        uint64_t deadline = 0ULL;
        clock_interval_to_deadline(kMuyuCameraLiveWaitDefaultMs, kMillisecondScale, &deadline);

        MuyuCameraLiveFrame frame{};
        RingStatus rc = RingStatus::kTimeout;
        IOLockLock(gCam.liveLock);
        for (;;) {
            rc = ring_.tryLeaseFrame(&frame);
            if (rc != RingStatus::kTimeout) break;
            const wait_result_t wr =
                IOLockSleepDeadline(gCam.liveLock, &waitEvent_, deadline, THREAD_ABORTSAFE);
            if (wr == THREAD_TIMED_OUT) {
                rc = ring_.tryLeaseFrame(&frame);
                break;
            }
            if (wr == THREAD_INTERRUPTED) {
                rc = RingStatus::kAborted;
                break;
            }
        }
        IOLockUnlock(gCam.liveLock);

        if (rc == RingStatus::kOk) {
            memcpy(args->structureOutput, &frame, sizeof(frame));
            args->structureOutputSize = sizeof(frame);
        }
        return ringStatusToIOReturn(rc);
    }

    IOReturn handleLiveRelease(IOExternalMethodArguments *args)
    {
        if (!args->structureInput || args->structureInputSize != sizeof(MuyuCameraLiveReleaseArgs)) {
            return kIOReturnBadArgument;
        }
        size_t outSz = 0U;
        IOLockLock(gCam.liveLock);
        const LiveHardwareOps hw = defaultLiveHwOps();
        const RingStatus rc = muyu_cam::dispatchLiveSelector(
            kMuyuCameraLiveRelease, args->structureInput, args->structureInputSize,
            nullptr, &outSz, ring_, gCam.liveArbiter, this, hw, mach_absolute_time());
        IOLockUnlock(gCam.liveLock);
        return ringStatusToIOReturn(rc);
    }

    IOReturn handleLiveLens(IOExternalMethodArguments *args)
    {
        if (!args->structureInput || args->structureInputSize != sizeof(MuyuCameraLiveLensArgs) ||
            !args->structureOutput || args->structureOutputSize < sizeof(MuyuCameraLiveLensState)) {
            return kIOReturnBadArgument;
        }
        size_t outSz = args->structureOutputSize;
        IOLockLock(gCam.liveLock);
        const LiveHardwareOps hw = defaultLiveHwOps();
        const RingStatus rc = muyu_cam::dispatchLiveSelector(
            kMuyuCameraLiveLens, args->structureInput, args->structureInputSize,
            args->structureOutput, &outSz,
            ring_, gCam.liveArbiter, this, hw, mach_absolute_time());
        IOLockUnlock(gCam.liveLock);
        if (rc == RingStatus::kOk) {
            args->structureOutputSize = static_cast<uint32_t>(outSz);
        }
        return ringStatusToIOReturn(rc);
    }

    void teardownSession(bool releaseRing)
    {
        IOBufferMemoryDescriptor *toRelease = nullptr;
        if (gCam.liveLock) {
            IOLockLock(gCam.liveLock);
            const LiveHardwareOps hw = defaultLiveHwOps();
            bool hwClean = false;
            if (gCam.liveArbiter.isOwner(this)) {
                if (hw.stopStream) (void)hw.stopStream(hw.ctx, ring_.sensor(), &hwClean);
                gCam.liveArbiter.release(this);
                if (gCam.activeClient == this) gCam.activeClient = nullptr;
            }
            ring_.stop(hwClean, nullptr);
            ++waitEvent_;
            IOLockWakeup(gCam.liveLock, &waitEvent_, false);
            gCam.startGate.cancel(this);
            if (releaseRing) {
                owningTask_ = nullptr;
                toRelease = ringDesc_;
                ringDesc_ = nullptr;
            }
            IOLockUnlock(gCam.liveLock);
        } else if (releaseRing) {
            owningTask_ = nullptr;
            toRelease = ringDesc_;
            ringDesc_ = nullptr;
        }
        if (toRelease) toRelease->release();
    }
};

OSDefineMetaClassAndStructors(MuyuCameraUserClient, IOUserClient)

// ============================================================================
// MuyuCamera : IOService (Sm8750PowerContract participant)
// ============================================================================
class MuyuCamera : public IOService {
    OSDeclareDefaultStructors(MuyuCamera)
    using super = IOService;

public:
    bool     enabled_ = false;
    bool     pmJoined_ = false;
    thread_t probeThread_ = nullptr;

    bool start(IOService *provider) override {
        if (!super::start(provider)) return false;
        const bool requested = parseEnabledBootArg();
        setProperty("muyu-camera-probe-entries",
                    static_cast<unsigned long long>(muyu_cam::kDefaultProbeTableCount), 32);
        setProperty("muyu-camera-mm-provider", kCameraProviders && (&muyu_camera_mm_vote != nullptr));
#ifdef MUYU_PERIPHERAL_PROBE_ONLY
        // Report board integration without opening any imaging device.
        setProperty("muyu-camera-rear-id-register", muyu_cam::kRearChipIdReg, 32);
        setProperty("muyu-camera-rear-id-expected", muyu_cam::kRearExpectedChipId, 32);
        setProperty("muyu-camera-rear-id-read", false);
        setProperty("muyu-camera-rear-power-up-steps", muyu_cam::kRearProbeUpCount, 32);
        setProperty("muyu-camera-rear-power-down-steps", muyu_cam::kRearProbeDownCount, 32);
        // Static requirements only. This build never acquires the CAM_CC
        // parents, submits an RPMh vote or reads a hardware register.
        setProperty("muyu-camera-rear-camcc-provider", false);
        setProperty("muyu-camera-rear-votes-requested", false);
        setProperty("muyu-camera-rear-cci-parent-hz-required", muyu_cam::kCci0Leaf.parentHz, 32);
        setProperty("muyu-camera-rear-cci-hz-required", muyu_cam::kCci0Leaf.hz(), 32);
        setProperty("muyu-camera-rear-mclk-parent-hz-required", muyu_cam::kMclk0Leaf.parentHz, 32);
        setProperty("muyu-camera-rear-mclk-hz-required", muyu_cam::kMclk0Leaf.hz(), 32);
        setProperty("muyu-camera-rear-mxc-min-vlvl", muyu_cam::kRearMxcMinVlvl, 32);
        setProperty("muyu-camera-rear-mx-min-vlvl", muyu_cam::kRearMxMinVlvl, 32);
        setProperty("muyu-camera-rear-mmcx-floor-vlvl", muyu_cam::kRearMmcxFloorVlvl, 32);
        setProperty("muyu-camera-probe-only", true);
        setProperty("muyu-camera-requested", requested);
        setProperty("muyu-camera-enabled", false);
        setProperty("muyu-camera-status", "observation-only");
        registerService();
        return true;
#endif
        enabled_ = requested;
        setProperty("muyu-camera-enabled", enabled_);
        if (!enabled_) {
            setProperty("muyu-camera-status", "disabled (pass muyu-camera=1 to enable)");
            return true;
        }

        IOLock *lock = IOLockAlloc();
        IOLock *expected = nullptr;
        if (!lock || !__atomic_compare_exchange_n(&gCam.liveLock, &expected, lock, false,
                                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (lock) IOLockFree(lock);
            enabled_ = false;
            return false;
        }
        gCam.enabled = true;
        gCam.startGate.resume();
        // Join the IOPMrootDomain power tree via Sm8750PowerContract so setPowerState(kOff)
        // collapses cam_cc_titan_top_gdsc (+ sub-GDSCs) and withdraws MMCX/MXC/MM0/MM1 votes.
        if (sm8750power::join(this) == kIOReturnSuccess) {
            pmJoined_ = true;
        }

        registerService();
        retain();
        if (kernel_thread_start(probeWorkerEntry, this, &probeThread_) == KERN_SUCCESS) {
            thread_deallocate(probeThread_);
            probeThread_ = nullptr;
        } else release();
        return true;
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override
    {
        if (!handler) return kIOReturnBadArgument;
        *handler = nullptr;
        if (type != 0U) return kIOReturnBadArgument;
        if (!enabled_ || !gCam.liveLock) return kIOReturnNotReady;
        if (!callerAuthorizedForCamera(owningTask, securityID)) return kIOReturnNotPermitted;

        MuyuCameraUserClient *uc = OSTypeAlloc(MuyuCameraUserClient);
        if (!uc) return kIOReturnNoMemory;
        if (!uc->initWithTask(owningTask, securityID, type, properties)) {
            uc->release();
            return kIOReturnBadArgument;
        }
        if (!uc->attach(this)) {
            uc->release();
            return kIOReturnError;
        }
        if (!uc->start(this)) {
            uc->detach(this);
            uc->release();
            return kIOReturnError;
        }
        *handler = uc;
        return kIOReturnSuccess;
    }

    void stop(IOService *provider) override {
        if (enabled_) {
            if (gCam.liveLock) {
                IOLockLock(gCam.liveLock);
                stopped_ = true;
                IOLockWakeup(gCam.liveLock, &sleeping_, false);
                sleeping_ = true;
                gCam.startGate.pause();
                while (probing_) IOLockSleep(gCam.liveLock, &probing_, THREAD_UNINT);
                MuyuCameraUserClient *uc = gCam.activeClient;
                if (uc) uc->retain();
                IOLockUnlock(gCam.liveLock);
                if (uc) {
                    uc->abortForSuspend();
                    uc->release();
                }
            }
            (void)muyu_camera_suspend();
            gCam.enabled = false;
            unmapCamCc();
        }
        if (pmJoined_) {
            PMstop();
            pmJoined_ = false;
        }
        super::stop(provider);
    }

    void free() override {
        // Clients and the delayed probe retain this service until their last lock use.
        if (enabled_) {
            IOLock *lock = __atomic_exchange_n(&gCam.liveLock, nullptr, __ATOMIC_ACQ_REL);
            if (lock) IOLockFree(lock);
        }
        super::free();
    }

    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *) override {
        if (!enabled_) return sm8750power::kAckNow;
        if (powerStateOrdinal == sm8750power::kOff) {
            if (gCam.liveLock) {
                IOLockLock(gCam.liveLock);
                sleeping_ = true;
                gCam.startGate.pause();
                while (probing_) IOLockSleep(gCam.liveLock, &probing_, THREAD_UNINT);
                MuyuCameraUserClient *uc = gCam.activeClient;
                if (uc) uc->retain();
                IOLockUnlock(gCam.liveLock);
                if (uc) {
                    uc->abortForSuspend();
                    uc->release();
                }
            }
            if (kCameraProviders && &muyu_uvc_suspend) muyu_uvc_suspend();
            const int rc = muyu_camera_suspend();
            setProperty("muyu-camera-pm-state", rc == 0 ? "suspended" : "suspend-error");
        } else if (powerStateOrdinal == sm8750power::kOn) {
            const int rc = muyu_camera_resume();
            IOLockLock(gCam.liveLock);
            if (!stopped_ && rc == 0) {
                sleeping_ = false;
                gCam.startGate.resume();
                IOLockWakeup(gCam.liveLock, &sleeping_, false);
            }
            IOLockUnlock(gCam.liveLock);
            if (rc == 0 && kCameraProviders && &muyu_uvc_resume) muyu_uvc_resume();
            setProperty("muyu-camera-pm-state", rc == 0 ? "ready" : "resume-error");
        }
        return sm8750power::kAckNow;
    }

private:
    bool stopped_ = false;
    bool probing_ = false;
    bool sleeping_ = false;
    static void probeWorkerEntry(void *arg, wait_result_t) {
        auto *self = static_cast<MuyuCamera *>(arg);
        IOSleep(4500U); // Allow IOUSBHostFamily / power rail providers to finish attaching.
        IOLockLock(gCam.liveLock);
        while (self->sleeping_ && !self->stopped_)
            IOLockSleep(gCam.liveLock, &self->sleeping_, THREAD_UNINT);
        self->probing_ = !self->stopped_;
        const bool probe = self->probing_;
        IOLockUnlock(gCam.liveLock);
        if (probe) self->runProbe();
        IOLockLock(gCam.liveLock);
        self->probing_ = false;
        IOLockWakeup(gCam.liveLock, &self->probing_, false);
        IOLockUnlock(gCam.liveLock);
        self->release();
        thread_terminate(current_thread());
    }

    void runProbe() {
        const int rc = muyu_camera_probe();
        if (rc == 0 && kCameraProviders && &muyu_uvc_start) {
            muyu_uvc_start();
        }
        char buf[256]{};
        (void)muyu_camera_report(buf, sizeof(buf));
        setProperty("muyu-camera-status", buf);
    }
};

OSDefineMetaClassAndStructors(MuyuCamera, IOService)

// ============================================================================
// C bridge API for Virtual UVC & board integration
// ============================================================================
extern "C" int muyu_camera_probe(void)
{
    if (!gCam.enabled) return static_cast<int>(Status::kDisabled);
    // An absent sensor table cannot yield a verified camera. Avoid MMIO,
    // votes or power transitions until a board route is actually supplied.
    if (!muyu_cam::kDefaultProbeTableCount) {
        for (uint32_t cam = 0; cam < muyu_cam::kCamCount; ++cam) {
            gCam.probe[cam] = muyu_cam::probeSensorFailClosed(
                {}, *muyu_cam::boardRoute(cam), nullptr, 0);
        }
        gCam.probed = true;
        return static_cast<int>(Status::kUnknownChipId);
    }
    if (!mapCamCc()) return static_cast<int>(Status::kBusError);

    PowerVotesOps votes{};
    votes.ctx = &gCam;
    votes.setVote = camSetVote;

    GdscOps gdsc{};
    gdsc.ctx = &gCam;
    gdsc.rd32 = camccRd32;
    gdsc.wr32 = camccWr32;
    gdsc.udelay = camDelayUs;

    SensorPowerOps spwr{};
    spwr.ctx = &gCam;
    spwr.stopStream = camStopStreamCb;
    spwr.setResetLow = camSetResetLowCb;
    spwr.setMclkEnable = camSetMclkCb;

    gCam.power.configure(votes, gdsc, spwr, true);

    const Status pwrRc = gCam.power.powerUp();
    if (pwrRc != Status::kOk) {
        return static_cast<int>(pwrRc);
    }

    // Probe sensors using the explicit fail-closed table (no fabricated SM8635 IDs).
    // 待对照 muyu 实时 FDT/厂商模块核实 before populating kDefaultProbeTable.
    ControlBusOps bus{};
    for (uint32_t cam = 0U; cam < muyu_cam::kCamCount; ++cam) {
        const auto *route = muyu_cam::boardRoute(cam);
        if (!route) continue;
        gCam.probe[cam] = muyu_cam::probeSensorFailClosed(
            bus, *route, muyu_cam::kDefaultProbeTable, muyu_cam::kDefaultProbeTableCount);
    }

    gCam.probed = true;
    // Park sensors safely idle / suspended until UVC actually streams.
    if (gCam.probe[muyu_cam::kCamRear].status != Status::kOk &&
        gCam.probe[muyu_cam::kCamFront].status != Status::kOk) {
        (void)gCam.power.enterSleep();
        return static_cast<int>(Status::kUnknownChipId);
    }
    return 0;
}

extern "C" int muyu_camera_start(uint32_t camIdx)
{
    if (!gCam.enabled) return static_cast<int>(Status::kDisabled);
    if (camIdx >= muyu_cam::kCamCount) return static_cast<int>(Status::kBadArg);
    if (gCam.probe[camIdx].status != Status::kOk) return static_cast<int>(Status::kUnknownChipId);
    if (gCam.power.state() == CamState::kSuspended) {
        const Status wrc = gCam.power.exitSleep();
        if (wrc != Status::kOk) return static_cast<int>(wrc);
    }
    if (gCam.power.state() == CamState::kReady) {
        const Status src = gCam.power.markStreaming();
        if (src != Status::kOk) return static_cast<int>(src);
    }
    gCam.streamingMask |= (1U << camIdx);
    return 0;
}

extern "C" void muyu_camera_stop(uint32_t camIdx)
{
    if (camIdx >= muyu_cam::kCamCount) return;
    gCam.streamingMask &= ~(1U << camIdx);
    if (gCam.streamingMask == 0U && gCam.power.state() == CamState::kStreaming) {
        (void)gCam.power.markReadyFromStream();
    }
}

extern "C" int muyu_camera_grab_yuy2(uint32_t camIdx, uint8_t *yuy2Dst,
                                     uint32_t dstW, uint32_t dstH,
                                     uint32_t *lastSeq, uint32_t)
{
    if (!gCam.enabled) return static_cast<int>(Status::kDisabled);
    if (!yuy2Dst || camIdx >= muyu_cam::kCamCount) return static_cast<int>(Status::kBadArg);
    if ((gCam.streamingMask & (1U << camIdx)) == 0U) return static_cast<int>(Status::kInvalidState);
    if (muyu_cam_isp::yuy2Bytes(dstW, dstH) == 0U) return static_cast<int>(Status::kBadArg);
    // Hardware frame capture requires verified sensor mode tables (待对照 muyu 实时 FDT/厂商模块核实);
    // fail explicitly with kNoFrame so Virtual UVC falls back cleanly to neutral BT.601 black.
    if (lastSeq) *lastSeq = gCam.frameSeq[camIdx];
    return static_cast<int>(Status::kNoFrame);
}

extern "C" int muyu_camera_suspend(void)
{
    if (!gCam.enabled) return 0;
    return static_cast<int>(gCam.power.enterSleep());
}

extern "C" int muyu_camera_resume(void)
{
    if (!gCam.enabled) return 0;
    return static_cast<int>(gCam.power.exitSleep());
}

extern "C" void muyu_camera_get_info(MuyuCameraInfo *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const auto &r = gCam.power.report();
    out->enabled        = gCam.enabled ? 1U : 0U;
    out->state          = static_cast<uint32_t>(r.state);
    out->rearProbed     = (gCam.probe[muyu_cam::kCamRear].status == Status::kOk) ? 1U : 0U;
    out->rearChipId     = gCam.probe[muyu_cam::kCamRear].observedChipId;
    out->frontProbed    = (gCam.probe[muyu_cam::kCamFront].status == Status::kOk) ? 1U : 0U;
    out->frontChipId    = gCam.probe[muyu_cam::kCamFront].observedChipId;
    out->heldVotesMask  = r.heldVotesMask;
    out->activeGdscMask = r.activeGdscMask;
    out->stuckVotesMask = r.stuckVotesMask;
    out->stuckGdscMask  = r.stuckGdscMask;
    out->powerUpCount   = r.powerUpCount;
    out->sleepCount     = r.sleepCount;
    out->wakeCount      = r.wakeCount;
    out->rollbackCount  = r.rollbackCount;
    out->lastError      = static_cast<int32_t>(r.lastError);
    out->failedStepBit  = r.failedStepBit;
}

extern "C" size_t muyu_camera_report(char *dst, size_t cap)
{
    if (!dst || cap == 0U) return 0U;
    MuyuCameraInfo info{};
    muyu_camera_get_info(&info);
    const int n = snprintf(
        dst, cap,
        "muyu-cam: en=%u state=%u rear=%u(0x%x) front=%u(0x%x) "
        "votes=0x%x gdsc=0x%x stuck=0x%x/0x%x pwr=%u/%u/%u rb=%u err=%d(0x%x)\n",
        info.enabled, info.state,
        info.rearProbed, info.rearChipId,
        info.frontProbed, info.frontChipId,
        info.heldVotesMask, info.activeGdscMask,
        info.stuckVotesMask, info.stuckGdscMask,
        info.powerUpCount, info.sleepCount, info.wakeCount,
        info.rollbackCount, info.lastError, info.failedStepBit);
    return (n > 0) ? ((static_cast<size_t>(n) < cap) ? static_cast<size_t>(n) : cap - 1U) : 0U;
}
