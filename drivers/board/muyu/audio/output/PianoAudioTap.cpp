// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only microphone tap service ("piano-mic-tap") and IOUserClient
// (PianoMicTapUserClient) published by MuyuAudioOutput for userland/audio-mic-ns.
// Reuses piano_audio_reparent_user_client() from PianoAudioDevice.cpp and keeps
// zero changes to existing kernel/kext ABIs.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include "AudioDriverHost.h"
#include "AudioTap.h"
#include "TapHold.h"

extern "C" int piano_audio_reparent_user_client(const OSMetaClass *meta);
extern "C" void muyu_audio_tap_set_header(PianoTapHeader *header);
extern "C" int muyu_audio_tap_client(int delta);

class PianoMicTap;

namespace {
IOLock *gTapLock = nullptr;
PianoTapHeader *gTapHeader = nullptr;
IOBufferMemoryDescriptor *gTapMemory = nullptr;
PianoMicTap *gTapService = nullptr;
bool gTapPublished = false;

static void muyu_audio_tap_init_lock(void)
{
    if (!gTapLock) gTapLock = IOLockAlloc();
}

static void muyu_audio_tap_free_lock(void)
{
    if (gTapLock) {
        IOLockFree(gTapLock);
        gTapLock = nullptr;
    }
}
}  // namespace

class PianoMicTap : public IOService {
    OSDeclareDefaultStructors(PianoMicTap)
    typedef IOService super;

public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

class PianoMicTapUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoMicTapUserClient)
    typedef IOUserClient super;
    muyuaudio::TapHold readerHold;

public:
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
    void releaseHold();
};

OSDefineMetaClassAndStructors(PianoMicTap, IOService)
OSDefineMetaClassAndStructors(PianoMicTapUserClient, IOUserClient)

IOReturn PianoMicTap::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                    OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != 0) return kIOReturnBadArgument;

    if (!gTapLock) return kIOReturnNotReady;
    IOLockLock(gTapLock);
    PianoTapHeader *hdr = gTapHeader;
    const bool ready = (hdr != nullptr && gTapMemory != nullptr);
    IOLockUnlock(gTapLock);
    if (!ready) return kIOReturnNotReady;

    const AudioDriverHost host = audioDriverHost(owningTask);
    if (!host.allowed()) {
        IOLockLock(gTapLock);
        if (gTapHeader) {
            const uint32_t n = __atomic_add_fetch(&gTapHeader->refused, 1u, __ATOMIC_ACQ_REL);
            if (n <= 8)
                IOLog("PianoMicTap: open refused (entitlement %d platform %d, need %s), count=%u\n",
                      host.entitled, host.platform, PIANO_TAP_ENTITLEMENT, n);
        }
        IOLockUnlock(gTapLock);
        return kIOReturnNotPermitted;
    }

    PianoMicTapUserClient *uc = OSTypeAlloc(PianoMicTapUserClient);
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

bool PianoMicTapUserClient::start(IOService *provider)
{
    if (!OSDynamicCast(PianoMicTap, provider) || !super::start(provider)) return false;
    const int open = readerHold.acquire(muyu_audio_tap_client);
    if (!open) return false;
    IOLog("PianoMicTap: client opened (active=%d)\n", open);
    return true;
}

void PianoMicTapUserClient::releaseHold()
{
    const int open = readerHold.release(muyu_audio_tap_client);
    if (open < 0) return;
    IOLog("PianoMicTap: client closed (active=%d)\n", open);
}

IOReturn PianoMicTapUserClient::clientClose()
{
    releaseHold();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void PianoMicTapUserClient::stop(IOService *provider)
{
    releaseHold();
    super::stop(provider);
}

IOReturn PianoMicTapUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                    IOMemoryDescriptor **memory)
{
    if (!options || !memory || type != PIANO_TAP_MEMORY || !gTapLock)
        return kIOReturnBadArgument;
    *memory = nullptr;
    IOLockLock(gTapLock);
    IOBufferMemoryDescriptor *mem = gTapMemory;
    if (mem) mem->retain();
    IOLockUnlock(gTapLock);
    if (!mem) return kIOReturnNotReady;
    *memory = mem;
    *options = kIOMapReadOnly;
    return kIOReturnSuccess;
}

IOReturn PianoMicTapUserClient::externalMethod(uint32_t, IOExternalMethodArguments *,
                                               IOExternalMethodDispatch *, OSObject *, void *)
{
    return kIOReturnUnsupported;
}

static int muyu_audio_tap_publish(void)
{
    if (!gTapLock) return -1;
    IOLockLock(gTapLock);
    if (gTapPublished) {
        IOLockUnlock(gTapLock);
        return 0;
    }
    IOLockUnlock(gTapLock);

    IOService *resources = IOService::getResourceService();
    if (!resources) return -1;
    const int linked = piano_audio_reparent_user_client(PianoMicTapUserClient::metaClass);
    IOLog("PianoMicTap: %s %s IOAudio2DeviceUserClient\n", PIANO_TAP_USER_CLIENT,
          linked ? "NOT linked under" : "linked under");

    const IOOptionBits opts =
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
    const vm_size_t bytes = (PIANO_TAP_BYTES + page_size - 1) & ~(vm_size_t)(page_size - 1);
    IOBufferMemoryDescriptor *mem =
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, bytes, page_size);
    if (!mem) return -1;
    auto *header = static_cast<PianoTapHeader *>(mem->getBytesNoCopy());
    if (!header) {
        mem->release();
        return -1;
    }
    bzero(header, bytes);
    audio_tap_init(header);

    PianoMicTap *svc = OSTypeAlloc(PianoMicTap);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        mem->release();
        return -1;
    }
    svc->setName(PIANO_TAP_SERVICE);
    svc->setProperty("piano-tap-contract",
                     "tap1:s16-48k-layout-1|2|4:ring16384:read-only:entitlement-driver-host");
    svc->setProperty("piano-tap-user-client", PIANO_TAP_USER_CLIENT);

    IOLockLock(gTapLock);
    if (gTapPublished) {
        IOLockUnlock(gTapLock);
        svc->release();
        mem->release();
        return 0;
    }
    gTapMemory = mem;
    gTapHeader = header;
    gTapService = svc;
    IOLockUnlock(gTapLock);

    muyu_audio_tap_set_header(header);
    if (!svc->attach(resources)) {
        muyu_audio_tap_set_header(nullptr);
        IOLockLock(gTapLock);
        gTapHeader = nullptr;
        gTapMemory = nullptr;
        gTapService = nullptr;
        IOLockUnlock(gTapLock);
        svc->release();
        mem->release();
        return -1;
    }
    if (!svc->start(resources)) {
        muyu_audio_tap_set_header(nullptr);
        IOLockLock(gTapLock);
        gTapHeader = nullptr;
        gTapMemory = nullptr;
        gTapService = nullptr;
        IOLockUnlock(gTapLock);
        svc->detach(resources);
        svc->release();
        mem->release();
        return -1;
    }

    IOLockLock(gTapLock);
    gTapPublished = true;
    IOLockUnlock(gTapLock);
    svc->registerService();
    return 0;
}

static void muyu_audio_tap_teardown(void)
{
    if (!gTapLock) return;
    IOLockLock(gTapLock);
    PianoMicTap *svc = gTapService;
    IOBufferMemoryDescriptor *mem = gTapMemory;
    gTapService = nullptr;
    gTapHeader = nullptr;
    gTapMemory = nullptr;
    gTapPublished = false;
    IOLockUnlock(gTapLock);

    // Disconnect backend writer before dropping the backing buffer reference.
    muyu_audio_tap_set_header(nullptr);

    if (svc) {
        svc->terminate(kIOServiceSynchronous);
        if (IOService *provider = svc->getProvider()) svc->detach(provider);
        svc->release();
    }
    if (mem) mem->release();
}
