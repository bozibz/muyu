// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Native V5a bounded transport adapted from the approved UniXNU frontend (UPSTREAM).
// Apple's 27.3 PV support opens this exact service/type0. Selectors:0 shared
// send/queue buffers,1/2 UUID register/deregister,3 copied vtpv message plus up
// to5 IOSurface IDs,4 queue-drained; notification type0. Replies are enqueued
// asynchronously; no guest-dependent wait is allowed inside selector3.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "PianoVideoVTContract.h"
#include "PianoVideoNative.h"

extern kmod_info_t g_kernel_kmod_info;
static IOBufferMemoryDescriptor *capture;
extern "C" {
void *droidvm_vthost_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t),
                                bool (*drained)(void *), task_t task, int pid);
bool droidvm_vthost_available(void);
void droidvm_vthost_client_close(void *host);
int droidvm_vthost_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount);
volatile uint32_t droidvm_vtpv_sent, droidvm_vtpv_dropped;
extern volatile uint32_t droidvm_vthost_sessions, droidvm_vthost_enc_sessions;
extern volatile uint32_t droidvm_vthost_frames_in, droidvm_vthost_frames_out;
extern volatile uint32_t droidvm_vthost_enc_frames_out, droidvm_vthost_vp9_frames_out, droidvm_vthost_av1_frames_out;
extern volatile uint32_t droidvm_vthost_zc_hits, droidvm_vthost_zc_misses;
extern volatile uint32_t droidvm_vthost_ack_avg_us, droidvm_vthost_prefetch_depth;
extern volatile uint32_t droidvm_vthost_errors, droidvm_vthost_error_stage;
extern volatile int32_t droidvm_vthost_error_value;
void piano_video_vt_publish_telemetry(void);
}
extern "C" int proc_selfpid(void);

namespace {
constexpr uint32_t FirstSendBytes = 0x4000;       // the framework's first request
constexpr uint64_t MaxSendBytes = pianovideo::vtcontract::kMaxMessageBytes;    // a message's limit (a compressed frame and its attachments)
constexpr uint32_t QueueBytes = pianovideo::vtcontract::kReplyQueueBytes; // 8 MiB host->guest queue for 4K IDR keyframes
constexpr uint32_t HeaderBytes = 48;              // the 'vtpv' atom
constexpr uint32_t MaxSurfaces = 5;
constexpr unsigned LogEntries = 32, CaptureEntries = 32, CaptureBytes = 8192;

uint32_t big32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t big64(const uint8_t *p) { return uint64_t(big32(p)) << 32 | big32(p + 4); }
}

extern "C" {
// One message from the guest: who sent it, its header, its IOSurfaces and its first payload bytes (after the header).
struct droidvm_vtpv_record {
    uint32_t seq, pid, length, surface_count;
    uint32_t type, flags;
    uint64_t request;
    uint8_t uuid[16];
    uint32_t surfaces[MaxSurfaces];
    uint32_t reserved;
    uint8_t payload[64];
};
// For the host rig: 1 the class registered, 2 the service published; selector calls by selector; opens; refused messages.
volatile uint32_t droidvm_vtpv_stage, droidvm_vtpv_opens, droidvm_vtpv_messages, droidvm_vtpv_refused, droidvm_vtpv_uuids;
volatile uint32_t droidvm_vtpv_selectors[8];
// registerNotificationPort: calls, the last type and result; the step buffers() last failed at (1 the queue, 2 its mapping,
// 3 the send buffer, 4 its mapping, 5 too large); clients closed.
volatile uint32_t droidvm_vtpv_notify_calls, droidvm_vtpv_notify_type, droidvm_vtpv_notify_result, droidvm_vtpv_buffer_fail;
volatile uint32_t droidvm_vtpv_closes;
struct droidvm_vtpv_record droidvm_vtpv_log[LogEntries];
volatile uint64_t droidvm_vtpv_capture_pa;
int piano_video_vt_attach(void);
}

// The first message of each type and direction, whole, into the capture region.
static IOLock *captureLock;
static void captureMessage(const uint8_t *bytes, uint32_t length, uint32_t direction) {
    if (!capture || !captureLock || length < HeaderBytes) return;
    const uint32_t type = big32(bytes + 8);
    IOLockLock(captureLock);
    uint8_t *region = static_cast<uint8_t *>(capture->getBytesNoCopy());
    for (unsigned i = 0; i < CaptureEntries; ++i) {
        uint8_t *slot = region + i * CaptureBytes;
        uint32_t used, dir;
        memcpy(&used, slot, 4);
        memcpy(&dir, slot + 4, 4);
        if (used && dir == direction && big32(slot + 8 + 8) == type) break;   // that type is kept already
        if (used) continue;
        const uint32_t kept = length < CaptureBytes - 8 ? length : CaptureBytes - 8;
        memcpy(slot + 4, &direction, 4);
        memcpy(slot + 8, bytes, kept);
        memcpy(slot, &length, 4);
        break;
    }
    IOLockUnlock(captureLock);
}

class AppleVideoToolboxParavirtualizationDriver;
static IOLock *gVtDriverLock;
static AppleVideoToolboxParavirtualizationDriver *gVtDriver;

class AppleVideoToolboxParavirtualizationDriver : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)
public:
    void publishTelemetry() {
        setProperty("piano-video-vt-opens", uint64_t(droidvm_vtpv_opens), 32);
        setProperty("piano-video-vt-closes", uint64_t(droidvm_vtpv_closes), 32);
        setProperty("piano-video-vt-messages", uint64_t(droidvm_vtpv_messages), 32);
        setProperty("piano-video-vt-refused", uint64_t(droidvm_vtpv_refused), 32);
        setProperty("piano-video-vt-sent", uint64_t(droidvm_vtpv_sent), 32);
        setProperty("piano-video-vt-dropped", uint64_t(droidvm_vtpv_dropped), 32);
        setProperty("piano-video-vt-dec-sessions", uint64_t(droidvm_vthost_sessions), 32);
        setProperty("piano-video-vt-enc-sessions", uint64_t(droidvm_vthost_enc_sessions), 32);
        setProperty("piano-video-vt-dec-frames-in", uint64_t(droidvm_vthost_frames_in), 32);
        setProperty("piano-video-vt-dec-frames", uint64_t(droidvm_vthost_frames_out), 32);
        setProperty("piano-video-vt-enc-frames", uint64_t(droidvm_vthost_enc_frames_out), 32);
        setProperty("piano-video-vt-vp9-frames", uint64_t(droidvm_vthost_vp9_frames_out), 32);
        setProperty("piano-video-vt-av1-frames", uint64_t(droidvm_vthost_av1_frames_out), 32);
        setProperty("piano-video-vt-errors", uint64_t(droidvm_vthost_errors), 32);
        setProperty("piano-video-vt-last-error", uint64_t(int64_t(droidvm_vthost_error_value)), 32);
        setProperty("piano-video-vt-last-error-stage", uint64_t(droidvm_vthost_error_stage), 32);
        setProperty("piano-video-vt-quarantine", uint64_t(int64_t(piano_video_native_quarantine_reason())), 32);
        setProperty("piano-video-vt-ready", uint64_t(piano_video_native_ready() ? 1u : 0u), 32);
        setProperty("piano-video-vt-enc-enabled", uint64_t(piano_video_native_enc_enabled() ? 1u : 0u), 32);
        setProperty("piano-video-vt-vp9-enabled", uint64_t(piano_video_native_vp9_enabled() ? 1u : 0u), 32);
        setProperty("piano-video-vt-av1-enabled", uint64_t(piano_video_native_av1_enabled() ? 1u : 0u), 32);
        setProperty("piano-video-vt-hevc10-enabled", uint64_t(piano_video_native_hevc10_enabled() ? 1u : 0u), 32);
        setProperty("piano-video-vt-direct-mode", uint64_t(piano_video_native_direct_mode()), 32);
        setProperty("piano-video-vt-irq-active", uint64_t(piano_video_native_irq_active() ? 1u : 0u), 32);
        setProperty("piano-video-vt-opp-mhz", uint64_t(piano_video_native_opp_mhz()), 32);
        setProperty("piano-video-vt-zc-hits", uint64_t(droidvm_vthost_zc_hits), 32);
        setProperty("piano-video-vt-zc-misses", uint64_t(droidvm_vthost_zc_misses), 32);
        const uint32_t avgAckUs = __atomic_load_n(&droidvm_vthost_ack_avg_us, __ATOMIC_RELAXED);
        setProperty("piano-video-vt-avg-ack-us", uint64_t(avgAckUs), 32);
        setProperty("piano-video-vt-avg-ack-ms", uint64_t(avgAckUs / 1000u), 32);
        setProperty("piano-video-vt-prefetch-depth", uint64_t(droidvm_vthost_prefetch_depth), 32);
    }
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
        // The 27.3 support framework's guest gate matches this IOClass and then calls IOServiceOpen(type 0).
        // It does not read kern.hv_vmm_present or a guest boolean property.  Keep a diagnostic property so the
        // registry records exactly what this service implements; IOUserClientClass is consumed by IOServiceOpen.
        setProperty("piano-video-vt-guest-gate", "IOServiceMatching(AppleVideoToolboxParavirtualizationDriver)+IOServiceOpen(type=0)");
        if (!gVtDriverLock) gVtDriverLock = IOLockAlloc();
        if (gVtDriverLock) {
            IOLockLock(gVtDriverLock);
            gVtDriver = this;
            IOLockUnlock(gVtDriverLock);
        } else {
            gVtDriver = this;
        }
        publishTelemetry();
        IOLog("PianoVideo: vt guest property published: gate=IOServiceMatching(AppleVideoToolboxParavirtualizationDriver)+IOServiceOpen(type=0), kern.hv_vmm_present untouched\n");
        // Synchronously: a process that writes kern.piano_video_vt finds the service as soon as the write returns.
        registerService(kIOServiceSynchronous);
        IOLog("PianoVideo: vt service started: AppleVideoToolboxParavirtualizationDriver user-client AppleVideoToolboxParavirtualizationUserClient\n");
        return true;
    }
    void stop(IOService *provider) override {
        if (gVtDriverLock) {
            IOLockLock(gVtDriverLock);
            if (gVtDriver == this) gVtDriver = nullptr;
            IOLockUnlock(gVtDriverLock);
        } else if (gVtDriver == this) {
            gVtDriver = nullptr;
        }
        IOService::stop(provider);
    }
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)

extern "C" void piano_video_vt_publish_telemetry(void) {
    AppleVideoToolboxParavirtualizationDriver *drv = nullptr;
    if (gVtDriverLock) {
        IOLockLock(gVtDriverLock);
        drv = gVtDriver;
        if (drv) drv->retain();
        IOLockUnlock(gVtDriverLock);
    }
    if (!drv) return;
    drv->publishTelemetry();
    drv->release();
}

class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)
    typedef IOUserClient super;
    task_t owner;
    IOLock *lock;
    IOBufferMemoryDescriptor *send;
    IOMemoryMap *sendMap;
    IOSharedDataQueue *queue;
    IOMemoryMap *queueMap;
    uint64_t capacity;
    uint8_t *snapshotBuf;
    uint64_t snapshotCap;
    IOLock *sendLock;     // the queue has one producer at a time: the guest's thread and the host's workers both send
    void *host;
    uint8_t uuids[32][16];
    unsigned uuidCount;
    unsigned rejectLogCount;
    static bool sendToGuest(void *transport, const uint8_t *bytes, uint32_t size);
    static bool guestDrained(void *transport);

    IOReturn buffers(uint64_t size, uint64_t *out);
    IOReturn message(uint64_t length, const uint64_t *surfaces, unsigned count, uint64_t *status);
public:
    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

bool AppleVideoToolboxParavirtualizationUserClient::initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) {
    if (type != 0 || !super::initWithTask(task, token, type, properties)) return false;
    owner = task;
    snapshotBuf = nullptr;
    snapshotCap = 0;
    rejectLogCount = 0;
    lock = IOLockAlloc();
    sendLock = IOLockAlloc();
    return lock && sendLock;
}

bool AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider) {
    if (!super::start(provider)) return false;
    droidvm_vtpv_opens = droidvm_vtpv_opens + 1;
    piano_video_vt_publish_telemetry();
    IOLog("PianoVideo: vt user client opened by pid %d (count %u)\n", proc_selfpid(), droidvm_vtpv_opens);
    host = droidvm_vthost_client_open(this, sendToGuest, guestDrained, owner, proc_selfpid());
    return host != nullptr;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::clientClose() {
    droidvm_vtpv_closes = droidvm_vtpv_closes + 1;
    IOLockLock(lock);
    void *closing = host;
    host = nullptr;
    droidvm_vthost_client_close(closing);
    IOLockUnlock(lock);
    piano_video_vt_publish_telemetry();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void AppleVideoToolboxParavirtualizationUserClient::free() {
    if (host) { droidvm_vthost_client_close(host); host = nullptr; }
    OSSafeReleaseNULL(sendMap);
    OSSafeReleaseNULL(send);
    OSSafeReleaseNULL(queueMap);
    OSSafeReleaseNULL(queue);
    if (snapshotBuf) { IOFree(snapshotBuf, snapshotCap); snapshotBuf = nullptr; snapshotCap = 0; }
    if (lock) IOLockFree(lock);
    if (sendLock) IOLockFree(sendLock);
    super::free();
}

// Selector 0: the send buffer at least `size` bytes (a new one, mapped anew, when it must grow; the framework stops using the
// old one as it takes the answer) and the queue, made and mapped once.
IOReturn AppleVideoToolboxParavirtualizationUserClient::buffers(uint64_t size, uint64_t *out) {
    if (size > MaxSendBytes) { droidvm_vtpv_buffer_fail = 5; return kIOReturnNoMemory; }
    size = size < FirstSendBytes ? FirstSendBytes : (size + page_size - 1) & ~uint64_t(page_size - 1);
    if (size > MaxSendBytes + page_size) { droidvm_vtpv_buffer_fail = 5; return kIOReturnNoMemory; }
    if (!queue) {
        queue = IOSharedDataQueue::withCapacity(QueueBytes);
        if (!queue) { droidvm_vtpv_buffer_fail = 1; return kIOReturnNoMemory; }
        IOMemoryDescriptor *memory = queue->getMemoryDescriptor();
        queueMap = memory ? memory->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!queueMap) { droidvm_vtpv_buffer_fail = 2; return kIOReturnNoMemory; }
    }
    if (!send || size > capacity) {
        IOBufferMemoryDescriptor *buffer =
            IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                                                      size, page_size);
        IOMemoryMap *map = buffer ? buffer->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        if (!map) {
            droidvm_vtpv_buffer_fail = buffer ? 4 : 3;
            OSSafeReleaseNULL(buffer);
            return kIOReturnNoMemory;
        }
        OSSafeReleaseNULL(sendMap);
        OSSafeReleaseNULL(send);
        send = buffer;
        sendMap = map;
        capacity = size;
    }
    out[0] = capacity;
    out[1] = sendMap->getAddress();
    out[2] = queueMap->getAddress();
    IOLog("PianoVideoVT V5a: selector0 pid %d capacity %llu shared-send-and-queue 1\n", proc_selfpid(), capacity);
    return kIOReturnSuccess;
}

// Selector3 snapshots a bounded message and its IOSurface IDs, then dispatches
// to the native frontend without waiting for any guest reply.
IOReturn AppleVideoToolboxParavirtualizationUserClient::message(uint64_t length, const uint64_t *surfaces, unsigned count,
                                                               uint64_t *status) {
    if (!send || length < HeaderBytes || length > capacity || length > MaxSendBytes) {
        droidvm_vtpv_refused = droidvm_vtpv_refused + 1;
        IOLog("PianoVideoVT V5c: send-event decision envelope-rejected pid %d bytes %llu status %08x\n",proc_selfpid(),length,kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    // The caller controls this shared mapping. Snapshot once and parse only the
    // private copy; a concurrent userspace mutation cannot change checked lengths.
    if (length > snapshotCap) {
        const uint64_t newCap = (length + 4095ull) & ~4095ull;
        uint8_t *nb = static_cast<uint8_t *>(IOMalloc(newCap));
        if (!nb) { IOLog("PianoVideoVT V5c: send-event decision snapshot-no-memory status %08x\n", kIOReturnNoMemory); return kIOReturnNoMemory; }
        if (snapshotBuf) IOFree(snapshotBuf, snapshotCap);
        snapshotBuf = nb;
        snapshotCap = newCap;
    }
    uint8_t *bytes = snapshotBuf;
    memcpy(bytes, send->getBytesNoCopy(), length);
    vtwire::Header checked;
    if (!vtwire::header(bytes, uint32_t(length), checked)) {
        IOLog("PianoVideoVT V5c: send-event decision header-rejected status %08x\n",kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    const bool hotFrame = checked.type == vtwire::cc("dfrm") || checked.type == vtwire::cc("Dbuf") || checked.type == vtwire::cc("Demt") ||
                          checked.type == vtwire::cc("efrm") || checked.type == vtwire::cc("Epba") || checked.type == vtwire::cc("Efds") ||
                          checked.type == vtwire::cc("Eemt");
    if (!hotFrame)
        IOLog("PianoVideoVT V5c: send-event type %08x flags %u request %llu bytes %llu decision snapshot\n",checked.type,checked.flags,checked.request,length);
    if (!pianovideo::vtcontract::message(bytes, uint32_t(length))) {
        IOLog("PianoVideoVT V5c: send-event request %llu decision atom-layout-rejected status %08x\n",checked.request,kIOReturnBadArgument);
        return kIOReturnBadArgument;
    }
    bool owned = checked.type == vtwire::cc("decs") || checked.type == vtwire::cc("encs") || checked.type == vtwire::cc("dcap");
    for (unsigned i = 0; i < uuidCount; ++i) if (!memcmp(uuids[i], checked.uuid, 16)) owned = true;
    if (!owned) { IOLog("PianoVideoVT V5c: send-event request %llu decision uuid-rejected status %08x\n",checked.request,kIOReturnNotPermitted); return kIOReturnNotPermitted; }
    const uint32_t seq = droidvm_vtpv_messages;
    droidvm_vtpv_record &r = droidvm_vtpv_log[seq % LogEntries];
    r.seq = seq;
    r.pid = uint32_t(proc_selfpid());
    r.length = uint32_t(length);
    r.type = big32(bytes + 8);
    r.flags = big32(bytes + 12);
    memcpy(r.uuid, bytes + 16, sizeof r.uuid);
    r.request = big64(bytes + 32);
    r.surface_count = 0;
    for (unsigned i = 0; i < count && i < MaxSurfaces && surfaces[i]; ++i) r.surfaces[r.surface_count++] = uint32_t(surfaces[i]);
    memset(r.payload, 0, sizeof r.payload);
    memcpy(r.payload, bytes + HeaderBytes, length - HeaderBytes < sizeof r.payload ? length - HeaderBytes : sizeof r.payload);
    captureMessage(bytes, uint32_t(length), 0);
    droidvm_vtpv_messages = seq + 1;
    if (!hotFrame)
        IOLog("PianoVideo: vt message %c%c%c%c received count %u\n", char(r.type >> 24), char(r.type >> 16), char(r.type >> 8), char(r.type), droidvm_vtpv_messages);
    uint32_t ids[MaxSurfaces];
    for (unsigned i = 0; i < r.surface_count; ++i) ids[i] = r.surfaces[i];
    const int rc = host ? droidvm_vthost_message(host, bytes, uint32_t(length), ids, r.surface_count) : -1;
    bool logSend = !hotFrame;
    if (!logSend && rc) {
        const unsigned nRej = ++rejectLogCount;
        logSend = (nRej <= 16u) || ((nRej & (nRej - 1u)) == 0u);
    }
    if (logSend)
        IOLog("PianoVideoVT V5c: send-event request %llu flags %u decision %s status %d\n",checked.request,checked.flags,host?(rc?"host-transport-rejected":"host-dispatched"):"host-closed",rc);
    *status = uint64_t(int64_t(rc));
    if (rc) droidvm_vtpv_refused = droidvm_vtpv_refused + 1;
    if (!hotFrame || rc || ((seq + 1u) & 15u) == 0u) piano_video_vt_publish_telemetry();
    return kIOReturnSuccess;
}

// Observe the queue under the producer lock. Do not consume an entry,
// dereference a guest payload, or treat empty as a successful callback.
bool AppleVideoToolboxParavirtualizationUserClient::guestDrained(void *transport) {
    auto *self = static_cast<AppleVideoToolboxParavirtualizationUserClient *>(transport);
    IOLockLock(self->sendLock);
    const bool empty = self->queue && self->queue->peek() == nullptr;
    IOLockUnlock(self->sendLock);
    return empty;
}

// A message to the guest, into its queue (whose notification wakes the framework's dequeue loop).
bool AppleVideoToolboxParavirtualizationUserClient::sendToGuest(void *transport, const uint8_t *bytes, uint32_t size) {
    auto *self = static_cast<AppleVideoToolboxParavirtualizationUserClient *>(transport);
    captureMessage(bytes, size, 1);
    IOLockLock(self->sendLock);
    const bool sent = self->queue && self->queue->enqueue(const_cast<uint8_t *>(bytes), size);
    IOLockUnlock(self->sendLock);
    vtwire::Header h;const bool valid=vtwire::header(bytes,size,h);
    const bool hot = valid && (h.type == vtwire::cc("dfrm") || h.type == vtwire::cc("Dbuf") || h.type == vtwire::cc("Demt") ||
                               h.type == vtwire::cc("efrm") || h.type == vtwire::cc("Epba") || h.type == vtwire::cc("Efds") ||
                               h.type == vtwire::cc("Eemt"));
    if (!hot || !sent)
        IOLog("PianoVideoVT V5c: reply-queue type %08x flags %u request %llu bytes %u decision %s\n",valid?h.type:0,valid?h.flags:0,valid?h.request:0,size,sent?"enqueued":"dropped");
    if (sent) droidvm_vtpv_sent = droidvm_vtpv_sent + 1;
    else { droidvm_vtpv_dropped = droidvm_vtpv_dropped + 1; IOLog("PianoVideoVT V5a: transport DROP size %u queueCap %u\n", size, QueueBytes); }
    if (!sent) piano_video_vt_publish_telemetry();
    return sent;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                                       IOExternalMethodDispatch *, OSObject *, void *) {
    if (!a) return kIOReturnBadArgument;
    if (selector < 8) droidvm_vtpv_selectors[selector] = droidvm_vtpv_selectors[selector] + 1;
    IOReturn result = kIOReturnUnsupported;
    IOLockLock(lock);
    switch (selector) {
    case 0:
        if (!a->scalarInput || !a->scalarOutput || a->scalarInputCount != 1 || a->scalarOutputCount < 3) { result = kIOReturnBadArgument; break; }
        result = buffers(a->scalarInput[0], a->scalarOutput);
        if (!result) a->scalarOutputCount = 3;
        break;
    case 1: case 2:
        if (a->structureInputSize != 16 || !a->structureInput) { result = kIOReturnBadArgument; break; }
        { unsigned found = uuidCount;
          for (unsigned i = 0; i < uuidCount; ++i) if (!memcmp(uuids[i], a->structureInput, 16)) { found = i; break; }
          if (selector == 1) {
            if (found == uuidCount) {
              if (uuidCount == 32) { result = kIOReturnNoResources; break; }
              memcpy(uuids[uuidCount++], a->structureInput, 16);
              droidvm_vtpv_uuids = droidvm_vtpv_uuids + 1;
            }
          } else {
            if (found == uuidCount) { result = kIOReturnBadArgument; break; }
            memcpy(uuids[found], uuids[--uuidCount], 16);
          }
          result = kIOReturnSuccess;
        }
        break;
    case 3:
        if (!a->scalarInput || !a->scalarOutput || a->scalarInputCount < 1 || a->scalarInputCount > 1 + MaxSurfaces || a->scalarOutputCount < 1) {
            IOLog("PianoVideoVT V5c: send-event decision scalar-shape-rejected inputs %u outputs %u status %08x\n",a->scalarInputCount,a->scalarOutputCount,kIOReturnBadArgument);
            result = kIOReturnBadArgument;
            break;
        }
        result = message(a->scalarInput[0], a->scalarInput + 1, a->scalarInputCount - 1, a->scalarOutput);
        if (!result) a->scalarOutputCount = 1;
        break;
    case 4:
        result = kIOReturnSuccess;
        break;
    }
    IOLockUnlock(lock);
    return result;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t) {
    droidvm_vtpv_notify_calls = droidvm_vtpv_notify_calls + 1;
    droidvm_vtpv_notify_type = type;
    if (type != 0) { droidvm_vtpv_notify_result = kIOReturnBadArgument; return kIOReturnBadArgument; }
    IOLockLock(lock);
    IOReturn result = kIOReturnNotReady;
    if (!queue) {
        uint64_t out[3];
        result = buffers(FirstSendBytes, out);
    }
    if (queue) {
        queue->setNotificationPort(port);
        result = kIOReturnSuccess;
    }
    IOLockUnlock(lock);
    droidvm_vtpv_notify_result = uint32_t(result);
    IOLog("PianoVideoVT V5a: notification type %u pid %d status %08x\n", type, proc_selfpid(), result);
    return result;
}

#define PIANO_VIDEO_LATE_INIT(file) extern "C" void piano_video_late_init_##file(void) __asm__("__GLOBAL__sub_I_" #file ".cpp");
PIANO_VIDEO_LATE_INIT(PianoVideoVTParavirt)

// Publishes the service on IOResources, once.
static int publish(void) {
    if (droidvm_vtpv_stage != 1) return droidvm_vtpv_stage == 2 ? 0 : -1;
    if (!droidvm_vthost_available()) return -1;   // no codec to stand for: VideoToolbox keeps its own
    capture = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) |
                                                               IOOptionBits(kIOMemoryPhysicallyContiguous),
                                                               CaptureEntries * CaptureBytes, 0x0000fffffffff000ULL);
    captureLock = IOLockAlloc();
    if (capture) {
        bzero(capture->getBytesNoCopy(), CaptureEntries * CaptureBytes);
        droidvm_vtpv_capture_pa = capture->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    }
    IOService *resources = IOService::getResourceService();
    AppleVideoToolboxParavirtualizationDriver *driver = OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
    if (!driver || !resources || !driver->init() || !driver->attach(resources)) {
        OSSafeReleaseNULL(driver);
        return -1;
    }
    if (!driver->start(resources)) {
        driver->detach(resources);
        driver->release();
        return -1;
    }
    driver->release();
    droidvm_vtpv_stage = 2;
    return 0;
}

static IOLock *publishLock;

static int droidvm_vtpv_sysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int value = int(droidvm_vtpv_stage);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 1) return EINVAL;
    IOLockLock(publishLock);
    const int published = publish();
    IOLockUnlock(publishLock);
    return published ? EIO : 0;
}

static struct sysctl_oid droidvm_vtpv_oid;

// Registers the classes in their own OSMetaClass module load (the static initializer staged for this call, as the other board
// classes are) and the sysctl, and with piano-video-vt=1 publishes the service.
int piano_video_vt_attach(void) {
    if (droidvm_vtpv_stage) return -1;
    void *module = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!module) return -1;
    piano_video_late_init_PianoVideoVTParavirt();
    if (OSMetaClass::postModLoad(module)) return -1;
    droidvm_vtpv_stage = 1;
    if (!(publishLock = IOLockAlloc())) return -1;
    droidvm_vtpv_oid.oid_parent = &sysctl__kern_children;
    droidvm_vtpv_oid.oid_number = OID_AUTO;
    // CTLFLAG_OID2: the structure carries oid_descr and oid_version (SYSCTL_OID sets it; arm64 panics without it).
    droidvm_vtpv_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    droidvm_vtpv_oid.oid_name = "piano_video_vt";
    droidvm_vtpv_oid.oid_handler = droidvm_vtpv_sysctl;
    droidvm_vtpv_oid.oid_fmt = "I";
    droidvm_vtpv_oid.oid_descr = "VideoToolbox paravirtualization: 1 classes registered, 2 service published; write 1 to publish";
    droidvm_vtpv_oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&droidvm_vtpv_oid);
    uint32_t enabled = 1;
    PE_parse_boot_argn("piano-video-vt", &enabled, sizeof enabled);
    return enabled ? publish() : 0;
}
