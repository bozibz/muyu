// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuVirtualUvc.cpp - Pure-kernel Virtual UVC 1.1 Camera Host Controller for SM8635 (muyu).
//
// Reuses the verified macOS 26C5035r AppleUSBHostController & AppleUSBHostPort ABI
// (OriginalUsbUvcABI.h generated from usb-uvc-26C5035r.json) to expose probed cameras as
// USB 2.0 High-Speed UVC 1.1 Bulk-IN cameras (1280x720 YUY2 @ 30fps).
//
// Rear is enumerated on Port 1 (PID 0x8551) and Front on Port 2 (PID 0x8550) so IOKit LIFO
// discovery selects Front by default as systemPreferredCamera.
//
// Sleep/power hardening: controller & ports propagate kOff/kOn to quiesce Bulk-IN streaming
// and trigger MuyuCamera's GDSC collapse + MMCX/MXC/MM0/MM1 vote withdrawal.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <string.h>

#include "OriginalUsbUvcABI.h"
#include "MuyuCameraBoard.h"
#include "MuyuCameraIsp.h"
#include "MuyuUvcProto.h"

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
struct MuyuCameraInfo;
void muyu_camera_get_info(MuyuCameraInfo *out);
int  muyu_camera_start(uint32_t camIdx);
void muyu_camera_stop(uint32_t camIdx);
int  muyu_camera_grab_yuy2(uint32_t camIdx, uint8_t *yuy2Dst, uint32_t dstW, uint32_t dstH,
                           uint32_t *lastSeq, uint32_t timeoutMs);
int  muyu_camera_suspend(void);
int  muyu_camera_resume(void);
}

namespace {

using muyu_uvc::kCamRear;
using muyu_uvc::kCamFront;
using muyu_uvc::kCamCount;
using muyu_uvc::kFrameBytes;
using muyu_uvc::kFrameWidth;
using muyu_uvc::kFrameHeight;
using muyu_uvc::kHeaderBytes;
using muyu_uvc::UsbSetupPacket;
using muyu_uvc::UvcDeviceProtoState;
using muyu_uvc::PortAssignment;
using muyu_uvc::CtrlStatus;

constexpr uint32_t kUsbSpeedHigh   = 2U;
constexpr uint64_t kRetryBackoffNs = 500000000ULL;
constexpr uint32_t kIdleCloseMs    = 500U;
constexpr uint32_t kFrameWaitMs    = 100U;
constexpr uint32_t kWakePollMs     = 500U;
constexpr size_t   kMaxQueue       = 64U;

struct CreatePipeArgs {
    const void *endpointDescriptor;
    const void *configurationDescriptor;
    IOService  *device;
    IOService  *interface;
};

struct QueuedReq {
    void     *req = nullptr;
    void     *pipe = nullptr;
    uint32_t  camIdx = 0U;
    bool      isBulk = false;
};

struct UvcStats {
    uint32_t stage = 0U;
    uint32_t portsCreated = 0U;
    uint32_t devicesCreated = 0U;
    uint32_t pipesCreated = 0U;
    uint32_t ctrlReqs = 0U;
    uint32_t ctrlDone = 0U;
    uint32_t bulkReqs = 0U;
    uint32_t bulkFramesSent = 0U;
    uint32_t bulkAborts = 0U;
    uint32_t streamOpens = 0U;
    uint32_t streamCloses = 0U;
    uint32_t suspends = 0U;
    uint32_t resumes = 0U;
};

static UvcStats gUvcStats;
static uint32_t gUvcStarted;

static uint64_t nowNanoseconds()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static uint64_t nowMicroframes()
{
    return nowNanoseconds() / 125000ULL;
}

struct MuyuCameraInfoMirror {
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

static bool camIsProbed(uint32_t camIdx)
{
    MuyuCameraInfoMirror info{};
    muyu_camera_get_info(reinterpret_cast<MuyuCameraInfo *>(&info));
    if (!info.enabled) return false;
    if (camIdx == kCamRear)  return info.rearProbed != 0U;
    if (camIdx == kCamFront) return info.frontProbed != 0U;
    return false;
}

} // namespace

// ============================================================================
// MuyuVirtualUvcPort : AppleUSBHostPort
// ============================================================================
class MuyuVirtualUvcPort : public AppleUSBHostPort {
    OSDeclareDefaultStructors(MuyuVirtualUvcPort)
public:
    uint32_t   camIdx = 0U;
    bool       powered = true;
    IOService *createdDev = nullptr;

    IOReturn PORT_POWER_OFF() override {
        powered = false;
        return kIOReturnSuccess;
    }
    IOReturn PORT_POWER_ON() override {
        powered = true;
        return kIOReturnSuccess;
    }
    IOReturn PORT_SUSPEND() override {
        return kIOReturnSuccess;
    }
    IOReturn PORT_RESUME() override {
        return kIOReturnSuccess;
    }
    IOService *PORT_RESET_AND_CREATE_DEVICE(uint32_t options) override {
        IOService *dev = this->PORT_CREATE_DEVICE(options);
        if (dev) createdDev = dev;
        return dev;
    }
    IOReturn PORT_GET_STATUS_GATED(uint32_t &status) override {
        status |= this->PORT_GET_PORT_TYPE();
        if (powered) {
            status |= 0x0300U | 0x1000U; // Connected High-Speed + Enabled
        }
        return kIOReturnSuccess;
    }
    uint32_t PORT_GET_SPEED() override {
        return powered ? kUsbSpeedHigh : 8U /* None */;
    }
};

OSDefineMetaClassAndStructors(MuyuVirtualUvcPort, AppleUSBHostPort)

// ============================================================================
// MuyuVirtualUvcController : AppleUSBHostController
// ============================================================================
class MuyuVirtualUvcController : public AppleUSBHostController {
    OSDeclareDefaultStructors(MuyuVirtualUvcController)
    using super = AppleUSBHostController;
public:
    IOLock              *qLock = nullptr;
    QueuedReq            queue[kMaxQueue]{};
    size_t               qCount = 0U;
    void                *ctrlDoneQ[kMaxQueue]{};
    size_t               ctrlDoneCnt = 0U;
    bool                 ctrlThreadRunning = false;
    bool                 ctrlThreadStop = false;
    UvcDeviceProtoState  proto{};
    IOService           *devByCam[kCamCount]{};
    MuyuVirtualUvcPort  *ports[kCamCount]{};
    uint32_t             portCamMap[kCamCount + 1U]{}; // portNum (1..2) -> camIdx
    uint32_t             numPorts = 0U;
    uint16_t             nextUsbAddr = 0U;
    bool                 portsCreatedFlag = false;
    bool                 streamerRunning = false;
    bool                 streamerStop = false;
    bool                 suspended = false;
    uint8_t             *yuy2Buf = nullptr;

    bool init(OSDictionary *dict = nullptr) override {
        if (!super::init(dict)) return false;
        qLock = IOLockAlloc();
        proto.reset();
        return qLock != nullptr;
    }

    bool start(IOService *provider) override {
        if (!super::start(provider)) return false;
        if (!ctrlThreadRunning) {
            ctrlThreadRunning = true;
            ctrlThreadStop = false;
            thread_t thr = nullptr;
            if (kernel_thread_start(ctrlCompleterEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                ctrlThreadRunning = false;
            }
        }
        if (!portsCreatedFlag) {
            if (this->HC_CREATE_PORTS() != kIOReturnSuccess) return false;
        }
        return true;
    }

    void free() override {
        if (qLock) {
            IOLockLock(qLock);
            streamerStop = true;
            ctrlThreadStop = true;
            IOLockWakeup(qLock, &ctrlDoneCnt, false);
            IOLockWakeup(qLock, &qCount, false);
            IOLockUnlock(qLock);
        }
        if (yuy2Buf) { IOFreeData(yuy2Buf, kFrameBytes); yuy2Buf = nullptr; }
        if (qLock) { IOLockFree(qLock); qLock = nullptr; }
        super::free();
    }

    void enterSuspend() {
        IOLockLock(qLock);
        suspended = true;
        streamerStop = true;
        IOLockWakeup(qLock, &qCount, false);
        IOLockUnlock(qLock);
        abortPipeReqs(nullptr, kIOReturnAborted);
        gUvcStats.suspends++;
    }

    void exitSuspend() {
        IOLockLock(qLock);
        suspended = false;
        streamerStop = false;
        IOLockUnlock(qLock);
        gUvcStats.resumes++;
    }

    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override {
        if (powerStateOrdinal == 0UL) {
            enterSuspend();
            (void)muyu_camera_suspend();
        } else {
            (void)muyu_camera_resume();
            exitSuspend();
        }
        return super::setPowerState(powerStateOrdinal, whatDevice);
    }

    static IOReturn completeReqAction(OSObject *, void *arg0, void *, void *, void *) {
        if (arg0) uvc_req_complete(arg0);
        return kIOReturnSuccess;
    }

    void completeReqOnWorkLoop(void *req) {
        if (!req) return;
        IOService *dev = uvc_req_get_device(req);
        IOWorkLoop *wl = dev ? dev->getWorkLoop() : this->getWorkLoop();
        if (wl) {
            (void)wl->runAction(completeReqAction, this, req);
        } else {
            uvc_req_complete(req);
        }
    }

    void enqueueCtrlDoneLocked(void *req) {
        if (ctrlDoneCnt < kMaxQueue) {
            ctrlDoneQ[ctrlDoneCnt++] = req;
            IOLockWakeup(qLock, &ctrlDoneCnt, true);
        }
    }

    static void ctrlCompleterEntry(void *arg, wait_result_t) {
        static_cast<MuyuVirtualUvcController *>(arg)->ctrlCompleterLoop();
        thread_terminate(current_thread());
    }

    void ctrlCompleterLoop() {
        for (;;) {
            void *req = nullptr;
            IOLockLock(qLock);
            while (ctrlDoneCnt == 0U && !ctrlThreadStop) {
                AbsoluteTime dl{};
                clock_interval_to_deadline(kWakePollMs, kMillisecondScale, &dl);
                (void)IOLockSleepDeadline(qLock, &ctrlDoneCnt, dl, THREAD_UNINT);
            }
            if (ctrlThreadStop && ctrlDoneCnt == 0U) {
                ctrlThreadRunning = false;
                IOLockUnlock(qLock);
                break;
            }
            req = ctrlDoneQ[0];
            for (size_t i = 1U; i < ctrlDoneCnt; ++i) ctrlDoneQ[i - 1U] = ctrlDoneQ[i];
            --ctrlDoneCnt;
            IOLockUnlock(qLock);

            completeReqOnWorkLoop(req);
            gUvcStats.ctrlDone++;
        }
    }

    IOReturn HC_CREATE_PORTS() override {
        if (portsCreatedFlag) return kIOReturnSuccess;
        portsCreatedFlag = true;
        IOReturn rc = super::HC_CREATE_PORTS();
        if (rc != kIOReturnSuccess) return rc;

        // Rear on Port 1 (PID 0x8551), Front on Port 2 (PID 0x8550) so IOKit LIFO
        // selects Front by default as systemPreferredCamera.
        PortAssignment assignments[kCamCount]{};
        uint32_t nCams = muyu_uvc::computePortAssignments(
            camIsProbed(kCamRear), camIsProbed(kCamFront), assignments);
        if (nCams > numPorts) nCams = numPorts;

        for (uint32_t i = 0U; i < nCams; ++i) {
            const PortAssignment &a = assignments[i];
            portCamMap[a.portNum] = a.camIdx;

            OSDictionary *pdict = OSDictionary::withCapacity(6);
            if (!pdict) continue;
            OSData *pnData = OSData::withBytes(&a.portNum, sizeof(a.portNum));
            OSData *pData  = OSData::withBytes(&a.portNum, sizeof(a.portNum));
            OSNumber *conn = OSNumber::withNumber(255ULL, 32); // Built-in connector
            OSNumber *loc  = OSNumber::withNumber(a.locId, 32);
            if (pnData) { pdict->setObject("usb-port-number", pnData); pnData->release(); }
            if (pData)  { pdict->setObject("port", pData); pData->release(); }
            if (conn)   { pdict->setObject("UsbConnector", conn); conn->release(); }
            if (loc)    { pdict->setObject("locationID", loc); loc->release(); }

            auto *port = new MuyuVirtualUvcPort;
            if (port && port->init(pdict)) {
                port->camIdx = a.camIdx;
                port->powered = true;
                if (port->attach(this)) {
                    if (port->start(this)) {
                        ports[i] = port;
                        port->registerService();
                        gUvcStats.portsCreated++;
                    } else {
                        port->detach(this);
                        port->release();
                    }
                } else {
                    port->release();
                }
            } else if (port) {
                port->release();
            }
            pdict->release();
        }
        return kIOReturnSuccess;
    }

    IOService *HC_CREATE_DEVICE(uint32_t speed, uint32_t routeOrPort, uint32_t options) override {
        uint16_t addr = ++nextUsbAddr;
        if (addr == 0U || addr > 127U) addr = nextUsbAddr = 1U;
        IOService *dev = this->HC_CREATE_IOUSB_DEVICE(speed ? speed : kUsbSpeedHigh, addr, options);
        if (dev) {
            uint32_t portNum = routeOrPort;
            if (portNum > kCamCount) portNum = (routeOrPort >> 20) & 0xFU;
            const uint32_t camIdx = (portNum >= 1U && portNum <= kCamCount)
                                        ? portCamMap[portNum]
                                        : portCamMap[1];
            if (camIdx < kCamCount) devByCam[camIdx] = dev;
            gUvcStats.devicesCreated++;
        }
        return dev;
    }

    IOReturn HC_DESTROY_DEVICE(IOService *dev) override {
        for (uint32_t i = 0U; i < kCamCount; ++i) {
            if (devByCam[i] == dev) {
                devByCam[i] = nullptr;
                muyu_camera_stop(i);
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_CREATE_PIPE_GATED(void *argsRaw, void **outPipe) override {
        if (!argsRaw || !outPipe) return kIOReturnBadArgument;
        const auto *a = static_cast<const CreatePipeArgs *>(argsRaw);
        const uint16_t addr = a->device ? uvc_dev_get_address(a->device) : 0U;
        void *pipe = uvc_pipe_create(a->endpointDescriptor, a->configurationDescriptor,
                                     this, a->device, a->interface,
                                     static_cast<uint8_t>(kUsbSpeedHigh), addr);
        *outPipe = pipe;
        if (!pipe) return kIOReturnNoMemory;
        gUvcStats.pipesCreated++;
        return kIOReturnSuccess;
    }

    uint32_t camForDevice(IOService *dev) const {
        if (dev) {
            for (uint32_t i = 0U; i < kCamCount; ++i) {
                if (ports[i] && (ports[i]->createdDev == dev || dev->getProvider() == ports[i])) {
                    return ports[i]->camIdx;
                }
            }
            for (uint32_t i = 0U; i < kCamCount; ++i) {
                if (devByCam[i] == dev) return i;
            }
            const uint16_t addr = uvc_dev_get_address(dev);
            if (addr >= 1U && addr <= kCamCount) return portCamMap[addr];
        }
        return portCamMap[1];
    }

    IOReturn handleControl(void *req, uint32_t camIdx, const UsbSetupPacket *s) {
        gUvcStats.ctrlReqs++;
        IOMemoryDescriptor *buf = uvc_req_get_buffer(req);
        const uint32_t ioLen = uvc_req_get_io_length(req);
        const bool isIn = (s->bmRequestType & 0x80U) != 0U;

        uint8_t inBuf[64]{};
        uint32_t inLen = 0U;
        if (!isIn && buf && ioLen > 0U) {
            inLen = (ioLen < sizeof(inBuf)) ? ioLen : static_cast<uint32_t>(sizeof(inBuf));
            buf->readBytes(0, inBuf, inLen);
        }

        uint8_t resp[256]{};
        uint32_t respLen = 0U;
        const CtrlStatus crc = muyu_uvc::handleControlRequest(
            proto, camIdx, *s, inBuf, inLen, resp, static_cast<uint32_t>(sizeof(resp)), respLen);

        IOReturn status = kIOReturnSuccess;
        if (crc == CtrlStatus::kNotResponding) status = kIOReturnNotResponding;
        else if (crc != CtrlStatus::kOk)       status = kIOReturnUnsupported;

        uint32_t xfer = 0U;
        if (status == kIOReturnSuccess) {
            if (isIn) {
                xfer = (respLen < ioLen) ? respLen : ioLen;
                if (buf && xfer > 0U) buf->writeBytes(0, resp, xfer);
            } else {
                xfer = ioLen;
            }
        }

        uvc_req_set_status(req, status);
        uvc_req_set_bytes_transferred(req, xfer);
        uvc_req_set_timestamp(req, mach_absolute_time());

        IOLockLock(qLock);
        if (ctrlDoneCnt < kMaxQueue) {
            enqueueCtrlDoneLocked(req);
            IOLockUnlock(qLock);
        } else {
            IOLockUnlock(qLock);
            uvc_req_complete(req);
            gUvcStats.ctrlDone++;
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_IO_GATED(void *req) override {
        if (!req) return kIOReturnBadArgument;
        IOService *dev = uvc_req_get_device(req);
        const uint32_t camIdx = camForDevice(dev);
        void *pipe = uvc_req_get_pipe(req);
        const auto *ep = pipe ? static_cast<const uint8_t *>(uvc_pipe_get_ep_desc(pipe, 0)) : nullptr;
        const uint8_t epAddr = ep ? ep[2] : 0U;
        const uint8_t epAttr = ep ? static_cast<uint8_t>(ep[3] & 0x03U) : 0U;

        if (!ep || (epAddr & 0x0FU) == 0U || epAttr == 0U) {
            const auto *setup = static_cast<const UsbSetupPacket *>(uvc_req_get_setup(req));
            if (setup) return handleControl(req, camIdx, setup);
        }

        const bool isBulk = (epAddr == 0x81U);
        IOLockLock(qLock);
        if (suspended || qCount >= kMaxQueue) {
            IOLockUnlock(qLock);
            uvc_req_set_status(req, suspended ? kIOReturnAborted : kIOReturnNoResources);
            uvc_req_set_bytes_transferred(req, 0U);
            uvc_req_complete(req);
            return kIOReturnSuccess;
        }
        queue[qCount++] = QueuedReq{req, pipe, camIdx, isBulk};
        if (isBulk) {
            gUvcStats.bulkReqs++;
            IOLockWakeup(qLock, &qCount, true);
        }
        bool needStartThread = isBulk && !streamerRunning;
        if (needStartThread) {
            streamerRunning = true;
            streamerStop = false;
        }
        IOLockUnlock(qLock);

        if (needStartThread) {
            thread_t thr = nullptr;
            if (kernel_thread_start(bulkStreamerEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                IOLockLock(qLock);
                streamerRunning = false;
                IOLockUnlock(qLock);
            }
        }
        return kIOReturnSuccess;
    }

    void abortPipeReqs(void *pipe, IOReturn status) {
        void *toAbort[kMaxQueue];
        size_t nAbort = 0U;

        IOLockLock(qLock);
        size_t dst = 0U;
        for (size_t i = 0U; i < qCount; ++i) {
            if (!pipe || queue[i].pipe == pipe) {
                toAbort[nAbort++] = queue[i].req;
            } else {
                queue[dst++] = queue[i];
            }
        }
        qCount = dst;
        IOLockUnlock(qLock);

        for (size_t i = 0U; i < nAbort; ++i) {
            gUvcStats.bulkAborts++;
            uvc_req_set_status(toAbort[i], status);
            uvc_req_set_bytes_transferred(toAbort[i], 0U);
            IOService *dev = uvc_req_get_device(toAbort[i]);
            IOWorkLoop *wl = dev ? dev->getWorkLoop() : nullptr;
            if (wl && !wl->inGate()) {
                IOLockLock(qLock);
                if (ctrlDoneCnt < kMaxQueue) {
                    enqueueCtrlDoneLocked(toAbort[i]);
                    IOLockUnlock(qLock);
                    continue;
                }
                IOLockUnlock(qLock);
            }
            uvc_req_complete(toAbort[i]);
        }
    }

    IOReturn HC_ABORT_PIPE_GATED(void *pipe, IOReturn status, IOService *) override {
        abortPipeReqs(pipe, status ? status : kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_CLEAR_PIPE_STALL_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_SUSPEND_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_RESUME_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_ADJUST_PIPE_GATED(void *, void *) override { return kIOReturnSuccess; }
    IOReturn HC_CLOSE_PIPE_GATED(void *pipe) override {
        abortPipeReqs(pipe, kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_ENABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_DISABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_CREATE_STREAM_GATED(void *, void *, uint32_t, void **) override { return kIOReturnUnsupported; }
    IOReturn HC_ABORT_STREAM_GATED(void *, IOReturn) override { return kIOReturnUnsupported; }
    IOReturn HC_CLOSE_STREAM_GATED(void *) override { return kIOReturnUnsupported; }
    void *HC_GET_DMA_COMMAND(uint32_t, uint32_t) override { return nullptr; }
    bool HC_FILTER_OCCURRED(void *) override { return false; }
    void HC_INTERRUPT_OCCURRED(void *, int) override {}
    uint64_t HC_GET_RAW_MICROFRAME() override { return nowMicroframes(); }
    uint64_t HC_MAKE_MICROFRAME(uint64_t frame, uint64_t) const override { return frame; }
    IOReturn HC_GEN_REF_MICROFRAME(uint64_t &out) override {
        out = nowMicroframes();
        return kIOReturnSuccess;
    }

    bool waitPopBulkReq(QueuedReq &out) {
        IOLockLock(qLock);
        for (;;) {
            for (size_t i = 0U; i < qCount; ++i) {
                if (queue[i].isBulk) {
                    out = queue[i];
                    for (size_t j = i + 1U; j < qCount; ++j) queue[j - 1U] = queue[j];
                    --qCount;
                    IOLockUnlock(qLock);
                    return true;
                }
            }
            if (streamerStop) {
                IOLockUnlock(qLock);
                return false;
            }
            AbsoluteTime dl{};
            clock_interval_to_deadline(kIdleCloseMs, kMillisecondScale, &dl);
            const int wr = IOLockSleepDeadline(qLock, &qCount, dl, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) {
                bool hasBulk = false;
                for (size_t i = 0U; i < qCount; ++i) {
                    if (queue[i].isBulk) { hasBulk = true; break; }
                }
                if (!hasBulk) {
                    IOLockUnlock(qLock);
                    return false;
                }
            }
        }
    }

    static void bulkStreamerEntry(void *arg, wait_result_t) {
        static_cast<MuyuVirtualUvcController *>(arg)->bulkStreamerLoop();
        thread_terminate(current_thread());
    }

    bool isStreamerStopped() {
        IOLockLock(qLock);
        const bool stop = streamerStop;
        IOLockUnlock(qLock);
        return stop;
    }

    void bulkStreamerLoop() {
        if (!yuy2Buf) yuy2Buf = static_cast<uint8_t *>(IOMallocData(kFrameBytes));
        if (!yuy2Buf) {
            IOLockLock(qLock);
            streamerRunning = false;
            IOLockUnlock(qLock);
            return;
        }

        uint32_t openCam = UINT32_MAX;
        uint32_t failedCam = UINT32_MAX;
        uint64_t lastRetryNs = 0ULL;
        uint32_t frameOff = kFrameBytes;
        uint32_t lastSeq = 0U;
        uint8_t  fid = 0U;
        uint32_t framePts = 0U;

        while (!isStreamerStopped()) {
            QueuedReq qr{};
            if (!waitPopBulkReq(qr)) break;

            if (openCam != qr.camIdx) {
                const uint64_t nowNs = nowNanoseconds();
                if (failedCam != qr.camIdx || (nowNs - lastRetryNs) >= kRetryBackoffNs) {
                    if (openCam < kCamCount) {
                        muyu_camera_stop(openCam);
                        gUvcStats.streamCloses++;
                    }
                    if (muyu_camera_start(qr.camIdx) == 0) {
                        openCam = qr.camIdx;
                        failedCam = UINT32_MAX;
                        gUvcStats.streamOpens++;
                    } else {
                        openCam = UINT32_MAX;
                        failedCam = qr.camIdx;
                        lastRetryNs = nowNs;
                    }
                    frameOff = kFrameBytes;
                    lastSeq = 0U;
                }
            }

            if (frameOff >= kFrameBytes) {
                bool gotReal = false;
                if (openCam < kCamCount) {
                    gotReal = (muyu_camera_grab_yuy2(openCam, yuy2Buf, kFrameWidth, kFrameHeight,
                                                     &lastSeq, kFrameWaitMs) >= 0);
                }
                if (!gotReal) {
                    muyu_cam_isp::fillNeutralBlackYuy2(yuy2Buf, kFrameBytes);
                    IOSleep(33U);
                }
                frameOff = 0U;
                fid ^= 1U;
                framePts = static_cast<uint32_t>((nowNanoseconds() / 1000ULL) * 48ULL);
            }

            IOMemoryDescriptor *buf = uvc_req_get_buffer(qr.req);
            const uint32_t reqLen = uvc_req_get_io_length(qr.req);
            bool isEof = false;
            const uint32_t payload = muyu_uvc::computeChunkSize(frameOff, reqLen, &isEof);

            uint8_t hdr[12]{};
            const uint16_t sof = static_cast<uint16_t>((nowMicroframes() >> 3) & 0x7FFU);
            muyu_uvc::buildPayloadHeader(hdr, fid, isEof, framePts, sof);

            uint32_t xfer = 0U;
            if (buf && reqLen >= kHeaderBytes) {
                buf->writeBytes(0, hdr, kHeaderBytes);
                if (payload > 0U) buf->writeBytes(kHeaderBytes, yuy2Buf + frameOff, payload);
                xfer = kHeaderBytes + payload;
            }
            frameOff += payload;
            if (isEof) gUvcStats.bulkFramesSent++;

            uvc_req_set_status(qr.req, kIOReturnSuccess);
            uvc_req_set_bytes_transferred(qr.req, xfer);
            uvc_req_set_timestamp(qr.req, mach_absolute_time());
            completeReqOnWorkLoop(qr.req);
        }

        if (openCam < kCamCount) {
            muyu_camera_stop(openCam);
            gUvcStats.streamCloses++;
        }

        IOLockLock(qLock);
        streamerRunning = false;
        IOLockUnlock(qLock);
    }
};

OSDefineMetaClassAndStructors(MuyuVirtualUvcController, AppleUSBHostController)

extern "C" void muyu_virtual_uvc_static_init(void) __asm__("__GLOBAL__sub_I_MuyuVirtualUvc.cpp");

static MuyuVirtualUvcController *gUvcController;

extern "C" void muyu_uvc_suspend(void)
{
    if (gUvcController) gUvcController->enterSuspend();
}

extern "C" void muyu_uvc_resume(void)
{
    if (gUvcController) gUvcController->exitSuspend();
}

extern "C" void muyu_uvc_start(void)
{
    uint32_t expected = 0U;
    if (!__atomic_compare_exchange_n(&gUvcStarted, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    gUvcStats.stage = 1U;
    uint32_t portCount = 0U;
    if (camIsProbed(kCamRear))  portCount++;
    if (camIsProbed(kCamFront)) portCount++;
    if (portCount == 0U) {
        gUvcStats.stage = 2U; // No verified sensors answered probe; do not publish ghost UVC nodes.
        return;
    }

    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBCommon");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { gUvcStats.stage = 91U; return; }
    muyu_virtual_uvc_static_init();
    if (OSMetaClass::postModLoad(handle)) { gUvcStats.stage = 92U; return; }

    IOService *platform = IOService::getPlatform();
    if (!platform) { gUvcStats.stage = 3U; return; }

    IOService *nub = new IOService;
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); gUvcStats.stage = 4U; return; }
    nub->setName("muyu-virtual-uvc");
    if (!nub->attach(platform) || !nub->start(platform)) {
        nub->detach(platform);
        nub->release();
        gUvcStats.stage = 5U;
        return;
    }

    auto *hc = new MuyuVirtualUvcController;
    if (!hc) { gUvcStats.stage = 6U; return; }

    OSDictionary *props = OSDictionary::withCapacity(6);
    if (props) {
        OSData *pc = OSData::withBytes(&portCount, sizeof(portCount));
        OSNumber *loc = OSNumber::withNumber(0x05000000ULL, 32);
        if (pc)  { props->setObject("port-count", pc); pc->release(); }
        if (loc) { props->setObject("locationID", loc); loc->release(); }
    }
    if (!hc->init(props)) {
        OSSafeReleaseNULL(props);
        hc->release();
        gUvcStats.stage = 7U;
        return;
    }
    OSSafeReleaseNULL(props);
    hc->numPorts = portCount;
    hc->setName("MuyuVirtualUvcController");

    if (!hc->attach(nub) || !hc->start(nub)) {
        hc->detach(nub);
        hc->release();
        gUvcStats.stage = 8U;
        return;
    }
    hc->registerService();
    gUvcController = hc;
    gUvcStats.stage = 10U;
}

extern "C" size_t muyu_uvc_report(char *dst, size_t cap)
{
    if (!dst || cap == 0U) return 0U;
    const int n = snprintf(
        dst, cap,
        "muyu-uvc: stage=%u ports=%u devs=%u pipes=%u ctrl=%u/%u bulk=%u frames=%u aborts=%u open=%u close=%u susp=%u res=%u\n",
        gUvcStats.stage, gUvcStats.portsCreated, gUvcStats.devicesCreated, gUvcStats.pipesCreated,
        gUvcStats.ctrlReqs, gUvcStats.ctrlDone, gUvcStats.bulkReqs, gUvcStats.bulkFramesSent,
        gUvcStats.bulkAborts, gUvcStats.streamOpens, gUvcStats.streamCloses,
        gUvcStats.suspends, gUvcStats.resumes);
    return (n > 0) ? ((static_cast<size_t>(n) < cap) ? static_cast<size_t>(n) : cap - 1U) : 0U;
}
