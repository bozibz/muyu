// SPDX-License-Identifier: BSD-2-Clause-Patent
// Publish built-in Speaker and Mic IOAudio2Device instances when MuyuAudioBackend marks
// PlaybackTransportReady / CaptureTransportReady, and handle sleep/wake via Sm8750PowerContract + AudioPower.
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include "../../../../common/include/Sm8750PowerContract.h"
#include "AudioPcm.h"
#include "AudioPower.h"
#include "PianoAudioTap.cpp"

extern "C" const PianoPcmTransport *muyu_audio_pcm_transport(void);
extern "C" int erhai_audio_devices_attach_mask(const PianoPcmTransport *, unsigned);

class MuyuAudioOutput : public IOService {
    OSDeclareDefaultStructors(MuyuAudioOutput)
    IOLock *publishLock = nullptr;
    thread_call_t publishCall = nullptr;
    IONotifier *interest = nullptr;
    unsigned publishedMask = 0;
    static constexpr unsigned kPmQueueCap = 16;
    bool pmJoined = false;
    bool pmSeenOn = false;
    bool pmSleeping = false;
    bool pmStopping = false;
    bool pmWorkerRunning = false;
    bool pmQueue[kPmQueueCap] = {};
    unsigned pmQueueHead = 0;
    unsigned pmQueueCount = 0;
    unsigned pmThreadCount = 0;

    void enqueuePowerLocked(bool wantSleep) {
        if (pmQueueCount == kPmQueueCap) {
            // Queue is full of alternating off/on transitions; drop the oldest pair so the
            // remaining sequence stays bounded and ends at wantSleep.
            pmQueueHead = (pmQueueHead + 2u) % kPmQueueCap;
            pmQueueCount -= 2u;
        }
        pmQueue[(pmQueueHead + pmQueueCount) % kPmQueueCap] = wantSleep;
        ++pmQueueCount;
    }

    bool dequeuePowerLocked(bool *outSleep) {
        if (!pmQueueCount) return false;
        *outSleep = pmQueue[pmQueueHead];
        pmQueueHead = (pmQueueHead + 1u) % kPmQueueCap;
        --pmQueueCount;
        return true;
    }
    static void publishLater(thread_call_param_t target, thread_call_param_t) {
        static_cast<MuyuAudioOutput *>(target)->publishReady();
    }
    static IOReturn changed(void *target, void *, UInt32 type, IOService *, void *, vm_size_t) {
        auto *self = static_cast<MuyuAudioOutput *>(target);
        if (type == kIOMessageServicePropertyChange && self->publishCall) thread_call_enter(self->publishCall);
        return kIOReturnSuccess;
    }
    void handlePower(bool sleep) {
        const PianoPcmTransport *transport = muyu_audio_pcm_transport();
        if (sleep) {
            const int devRc = piano_audio_devices_power(1);
            const int xportRc = (devRc == 0 && transport && transport->power)
                ? transport->power(transport->context, 1) : 0;
            if (const char *why = muyu_audio_sleep_cancel_reason(devRc, xportRc)) {
                setProperty("muyu-audio-sleep-ready", kOSBooleanFalse);
                const IOReturn cancel = sm8750power::cancelSystemSleep("MuyuAudioOutput", why);
                IOLog("MuyuAudioOutput: sleep-contract1: off FAILED (devRc=%d xportRc=%d); cancel %#x; %s\n",
                      devRc, xportRc, unsigned(cancel), why);
            }
        } else {
            const int xportRc = (transport && transport->power)
                ? transport->power(transport->context, 0) : 0;
            const int devRc = piano_audio_devices_power(0);
            if (xportRc != 0 || devRc != 0) {
                setProperty("muyu-audio-sleep-ready", kOSBooleanFalse);
                IOLog("MuyuAudioOutput: sleep-contract1: on FAILED (xportRc=%d devRc=%d)\n",
                      xportRc, devRc);
            } else {
                setProperty("muyu-audio-sleep-ready", kOSBooleanTrue);
            }
        }
    }

    void drainPowerQueue(bool alwaysAck) {
        unsigned handled = 0;
        bool ackedExtra = false;
        for (;;) {
            bool sleep = false;
            IOLockLock(publishLock);
            if (!dequeuePowerLocked(&sleep)) {
                if ((alwaysAck || (handled > 1u && !ackedExtra))) {
                    IOLockUnlock(publishLock);
                    acknowledgeSetPowerState();
                    ackedExtra = true;
                    alwaysAck = false;
                    IOLockLock(publishLock);
                    if (pmQueueCount) {
                        IOLockUnlock(publishLock);
                        continue;
                    }
                }
                pmWorkerRunning = false;
                if (pmThreadCount) --pmThreadCount;
                if (!pmThreadCount) IOLockWakeup(publishLock, &pmThreadCount, false);
                IOLockUnlock(publishLock);
                break;
            }
            IOLockUnlock(publishLock);
            handlePower(sleep);
            ++handled;
            ackedExtra = false;
        }
    }

    static void powerThread(void *target, wait_result_t) {
        auto *self = static_cast<MuyuAudioOutput *>(target);
        self->drainPowerQueue(true);
        self->release();
    }

    void publishReady() {
        IOLockLock(publishLock);
        IOService *provider = getProvider();
        unsigned mask = 0;
        if (provider && !provider->isInactive()) {
            if (provider->getProperty("PlaybackTransportReady") == kOSBooleanTrue) mask |= 1u;
            if (provider->getProperty("CaptureTransportReady") == kOSBooleanTrue) mask |= 2u;
        }
        const unsigned missing = mask & ~publishedMask;
        const PianoPcmTransport *transport = missing ? muyu_audio_pcm_transport() : nullptr;
        if (transport) {
            const int devices = erhai_audio_devices_attach_mask(transport, mask);
            const int stage = piano_audio_devices_stage();
            setProperty("PublishedDirections", devices >= 0 ? unsigned(devices) : 0u, 32);
            setProperty("FrontendStage", stage >= 0 ? unsigned(stage) : 0u, 32);
            if (devices > 0) publishedMask = unsigned(devices);
            IOLog("MuyuAudioOutput: published mask=%#x devices=%d stage=%d\n", mask, devices, stage);
        }
        if ((publishedMask & 2u) && !gTapPublished) {
            const bool tapOk = (muyu_audio_tap_publish() == 0);
            setProperty("MicTapPublished", tapOk ? kOSBooleanTrue : kOSBooleanFalse);
        }
        IOLockUnlock(publishLock);
    }

public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        muyu_audio_tap_init_lock();
        publishLock = IOLockAlloc();
        if (!publishLock) return false;
        publishCall = thread_call_allocate_with_options(
            publishLater, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
        if (!publishCall) {
            IOLockFree(publishLock);
            publishLock = nullptr;
            return false;
        }
        interest = provider->registerInterest(gIOGeneralInterest, changed, this);
        if (!interest) {
            thread_call_free(publishCall);
            publishCall = nullptr;
            IOLockFree(publishLock);
            publishLock = nullptr;
            return false;
        }
        pmJoined = (sm8750power::join(this) == kIOReturnSuccess);
        setProperty("muyu-audio-sleep-ready", pmJoined ? kOSBooleanTrue : kOSBooleanFalse);
        publishReady();
        registerService();
        return true;
    }

    IOReturn setPowerState(unsigned long state, IOService *) override {
        if (!pmJoined) return sm8750power::kAckNow;
        if (state == sm8750power::kOn && !pmSeenOn) {
            pmSeenOn = true;
            return sm8750power::kAckNow;
        }
        if (!pmSeenOn) return sm8750power::kAckNow;
        const bool wantSleep = (state == sm8750power::kOff);
        IOLockLock(publishLock);
        if (pmStopping || wantSleep == pmSleeping) {
            IOLockUnlock(publishLock);
            return sm8750power::kAckNow;
        }
        pmSleeping = wantSleep;
        enqueuePowerLocked(wantSleep);
        if (pmWorkerRunning) {
            IOLockUnlock(publishLock);
            return MUYU_AUDIO_PM_TIMEOUT_US;
        }
        pmWorkerRunning = true;
        ++pmThreadCount;
        IOLockUnlock(publishLock);
        retain();
        thread_t t = nullptr;
        if (kernel_thread_start(powerThread, this, &t) == KERN_SUCCESS) {
            thread_deallocate(t);
            return MUYU_AUDIO_PM_TIMEOUT_US;
        }
        release();
        if (wantSleep) {
            IOLockLock(publishLock);
            bool discarded = false;
            (void)dequeuePowerLocked(&discarded);
            pmSleeping = false;
            const bool more = (pmQueueCount != 0);
            if (!more) {
                pmWorkerRunning = false;
                if (pmThreadCount) --pmThreadCount;
                if (!pmThreadCount) IOLockWakeup(publishLock, &pmThreadCount, false);
            }
            IOLockUnlock(publishLock);
            setProperty("muyu-audio-sleep-ready", kOSBooleanFalse);
            const IOReturn cancel = sm8750power::cancelSystemSleep("MuyuAudioOutput", "no PM worker");
            IOLog("MuyuAudioOutput: sleep-contract1: no PM worker; cancel %#x; DMA retained\n",
                  unsigned(cancel));
            if (more) drainPowerQueue(false);
            return sm8750power::kAckNow;
        }
        drainPowerQueue(false);
        return sm8750power::kAckNow;
    }

    void stop(IOService *provider) override {
        if (publishLock) {
            IOLockLock(publishLock);
            pmStopping = true;
            while (pmThreadCount) IOLockSleep(publishLock, &pmThreadCount, THREAD_UNINT);
            IOLockUnlock(publishLock);
        }
        if (pmJoined) {
            PMstop();
            pmJoined = false;
        }
        if (interest) {
            interest->remove();
            interest = nullptr;
        }
        if (publishCall) thread_call_cancel_wait(publishCall);
        muyu_audio_tap_teardown();
        IOService::stop(provider);
    }

    void free() override {
        muyu_audio_tap_teardown();
        muyu_audio_tap_free_lock();
        if (publishCall) {
            thread_call_free(publishCall);
            publishCall = nullptr;
        }
        if (publishLock) {
            IOLockFree(publishLock);
            publishLock = nullptr;
        }
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(MuyuAudioOutput, IOService)
