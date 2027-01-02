// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuAneServices.cpp: Safe ANE discovery nubs backed by MuyuCdsp.
#include "MuyuAneServices.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <libkern/copyio.h>
#include <pexpert/pexpert.h>
#include <kern/sched_prim.h>
#include <string.h>
static_assert(sizeof(MuyuAneFrame) == 0xc38, "frame size");
static_assert(__builtin_offsetof(MuyuAneFrame, outputs) == 0x81c, "output count");
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>

// IOSurface.kext exports also used by GpuUserClient. Resolve IDs in the
// submitting task and transfer only the requested pair to the worker.
OSObject *aneLookup(OSObject *, uint32_t, task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
IOReturn anePort(OSObject *, task_t, OSObject *, uint32_t *)
    __asm("__ZN13IOSurfaceRoot28copyPortNameForSurfaceInTaskEP4taskP9IOSurfacePj");
uint64_t aneBytes(const OSObject *) __asm("__ZNK9IOSurface12getAllocSizeEv");

OSObject *aneSharedEvent(OSObject *) __asm("__ZNK29IOSurfaceSharedEventReference14getSharedEventEv");
void aneSignalCompleted(OSObject *, uint64_t) __asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");
extern "C" int proc_selfpid(void);

#define super IOService
OSDefineMetaClassAndStructors(H11ANEInUserClient, IOUserClient)
OSDefineMetaClassAndStructors(ANEDriver, IOService)
OSDefineMetaClassAndStructors(H11ANEIn, IOService)

namespace {
UInt32 gControlLogs = 0;

bool aneBackendAvailable(IOService *provider, bool allowStarting)
{
    auto *cdsp = provider->getProvider();
    OSObject *state = cdsp ? cdsp->copyProperty("muyu-cdsp-state") : nullptr;
    auto *name = OSDynamicCast(OSString, state);
    const bool ready = name && name->isEqualTo("ready");
    const bool starting = allowStarting && name &&
        (name->isEqualTo("starting") || name->isEqualTo("waiting-vpu") ||
         name->isEqualTo("pas-auth") || name->isEqualTo("glink-wait"));
    if (state) state->release();
    if (starting) IOLog("MuyuANE: opened controller during CDSP bring-up\n");
    return ready || starting;
}

IOReturn makeAneUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOService *owner,
                           IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    H11ANEInUserClient *client = new H11ANEInUserClient;
    if (!client) return kIOReturnNoMemory;
    const bool initialized = client->initWithTask(owningTask, securityID, type, properties);
    const bool attached = initialized && client->attach(owner);
    if (!attached || !client->start(owner)) {
        if (attached) client->detach(owner);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

void publishAneProperties(IOService *service, const char *name)
{
    // Discovery is experimental until native clients can submit all models.
    uint32_t enabled = 0;
    const bool discover = PE_parse_boot_argn("muyu-ane-discovery", &enabled, sizeof(enabled)) &&
                          enabled == 1;
    const bool root = !strcmp(name, "ANEDriver");
    service->setName(discover ? (root ? "ANEDriverRoot" : "H11ANE") : name);
    service->setProperty("IOClass", name);
    service->setProperty("IOUserClientClass", "H11ANEInUserClient");
    service->setProperty("ANEDeviceID", 0ULL, 32);
    service->setProperty("ANEDeviceCount", 1ULL, 32);
    service->setProperty("ANECoreCount", 1ULL, 32);
    // ANE clients also query the nested device descriptor. The current
    // transport has one execution slot shared by the resident programs.
    if (auto *properties = OSDictionary::withCapacity(5)) {
        if (auto *one = OSNumber::withNumber(1ULL, 32)) {
            properties->setObject("ANEDeviceCount", one);
            properties->setObject("ANECoreCount", one);
            if (discover) {
                properties->setObject(root ? "ANEDevicePropertyNumANEs" : "ANEDevicePropertyNumANECores", one);
            }
            // Select only the compiler target on the per-engine descriptor.
            // 17 alone still resolves to h11 in _ANEDeviceInfo on muyu.
            // 1709 pairs h17 with the reference engine's HWX subtype 9.
            // This is an ANE descriptor only. Execution remains on CDSP/HMX.
            uint32_t target = 0;
            if (discover && !root &&
                PE_parse_boot_argn("muyu-ane-hwx", &target, sizeof(target)) &&
                (target == 1 || target == 17 || target == 1709)) {
                if (auto *arch = OSString::withCString(target == 1 ? "h11" : "h17")) {
                    properties->setObject("ANEDevicePropertyTypeANEArchitectureTypeStr", arch);
                    arch->release();
                    if (target == 1709) {
                        if (auto *subtype = OSNumber::withNumber(9ULL, 32)) {
                            properties->setObject("ANEDevicePropertyANECPUSubType", subtype);
                            subtype->release();
                        }
                    }
                }
            }
            service->setProperty("DeviceProperties", properties);
            one->release();
        }
        properties->release();
    }
    service->setProperty("muyu-ane-backend", "cdsp-hmx");
    service->setProperty("muyu-ane-state", "waiting-for-model-lowering");
    service->setProperty("muyu-ane-userclient-version", 1ULL, 32);
    service->registerService();
    IOLog("MuyuCdsp: %s ANE discovery nub registered\n", name);
}

} // namespace

bool H11ANEInUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                      OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    // Only direct clients may submit as ordinary users. start() confines them
    // to the task-scoped native queue. Control and worker roles stay privileged.
    if (type != 1 && IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return false;
    fTask = owningTask;
    fType = type;
    return true;
}

bool H11ANEInUserClient::start(IOService *provider)
{
    if (fType == 1 && !OSDynamicCast(ANEDriver, provider)) return false;
    return super::start(provider);
}

void H11ANEInUserClient::stop(IOService *provider)
{
    super::stop(provider);
}

IOReturn H11ANEInUserClient::clientClose()
{
    __atomic_store_n(&fOpened, 0u, __ATOMIC_RELEASE);
    if (auto *device = OSDynamicCast(H11ANEIn, getProvider())) device->disconnect(this);
    if (auto *root = OSDynamicCast(ANEDriver, getProvider())) root->disconnect(this);
    terminate();
    return kIOReturnSuccess;
}

IOReturn H11ANEInUserClient::externalMethod(uint32_t selector,
                                            IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *)
{
    IOService *provider = getProvider();
    if (!provider || !args || isInactive()) return kIOReturnOffline;
    if (current_task() != fTask) return kIOReturnNotPrivileged;
    const unsigned stage = muyu_ane_stage(fType,selector);
    auto *root = OSDynamicCast(ANEDriver,provider);
    if (!root || stage == MuyuAneStageCount) return performMethod(provider,selector,args);
    IOLockLock(root->gate);
    const uint64_t generation = root->queue.observing ? muyu_ane_traffic_start(&root->traffic,stage) : 0;
    IOLockUnlock(root->gate);
    // Never hold the service lock over the call, callback, or a worker wait.
    IOReturn status = performMethod(provider,selector,args);
    if (generation) {
        IOLockLock(root->gate);
        if (root->queue.observing) muyu_ane_traffic_end(&root->traffic,stage,generation,status);
        IOLockUnlock(root->gate);
    }
    return status;
}

IOReturn H11ANEInUserClient::performMethod(IOService *provider, uint32_t selector,
                                           IOExternalMethodArguments *args)
{
    auto *device = OSDynamicCast(H11ANEIn, provider);
    if (fType != MuyuAneWorker &&
        __atomic_fetch_add(&gControlLogs, 1u, __ATOMIC_RELAXED) < 64u)
        IOLog("MuyuANE: %s type=%u selector=%u scalar=%u/%u bytes=%u/%u async=%u\n",
              provider->getName(), fType, selector, args->scalarInputCount, args->scalarOutputCount,
              args->structureInputSize, args->structureOutputSize, args->asyncWakePort ? 1u : 0u);
    if (fType != MuyuAneWorker && (selector == MuyuAneOpen || selector == MuyuAneClose)) {
        if (fType != 0 && fType != 1 && fType != MuyuAneController) return kIOReturnUnsupported;
        if (args->asyncWakePort || args->scalarInputCount || args->scalarOutputCount ||
            args->structureInputDescriptor || args->structureOutputDescriptor)
            return kIOReturnBadArgument;
        if (selector == MuyuAneClose) {
            if (args->structureInputSize || args->structureOutputSize) return kIOReturnBadArgument;
            if (auto *root = OSDynamicCast(ANEDriver, provider)) return root->disconnect(this, true);
            if (!__atomic_exchange_n(&fOpened, 0u, __ATOMIC_ACQ_REL)) return kIOReturnNotOpen;
            return kIOReturnSuccess;
        }
        // ANEServicesDeviceOpen passes ANEDeviceInfo in-place. Preserve
        // caller-owned fields. Never dereference user callback addresses.
        if (!args->structureInput || !args->structureOutput ||
            args->structureInputSize != MuyuAneOpenBytes || args->structureOutputSize != MuyuAneOpenBytes)
            return kIOReturnBadArgument;
        // aned retries DeviceOpen in a tight loop, then keeps the failed
        // session for the rest of the boot. Only its control handle may
        // open during bring-up. Program creation still needs a ready DSP.
        if (!aneBackendAvailable(provider, fType == MuyuAneController &&
                                  OSDynamicCast(ANEDriver, provider)))
            return kIOReturnNotReady;
        auto *root = OSDynamicCast(ANEDriver, provider);
        if (root && fType == 1) {
            const auto *info = static_cast<const uint8_t *>(args->structureInput);
            uint64_t pair[2];
            memcpy(pair, info + 8, sizeof(pair));
            IOLockLock(root->gate);
            if (fNotifying || __atomic_load_n(&fOpened, __ATOMIC_ACQUIRE)) {
                IOLockUnlock(root->gate);
                return kIOReturnExclusiveAccess;
            }
            fCallback = pair[0];
            fRefcon = pair[1];
            __atomic_store_n(&fOpened, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(root->gate);
        } else if (__atomic_exchange_n(&fOpened, 1u, __ATOMIC_ACQ_REL)) return kIOReturnExclusiveAccess;
        memmove(args->structureOutput, args->structureInput, MuyuAneOpenBytes);
        // Usage 1 is the direct submission client. Usage 2 owns program control.
        static_cast<uint8_t *>(args->structureOutput)[MuyuAneOpenStatusOffset] = fType == 1 ? 0 : 1;
        return kIOReturnSuccess;
    }
    if (fType == MuyuAneWorker && selector == MuyuAneRegisterModel) {
        if (auto *root = OSDynamicCast(ANEDriver, provider)) return root->registerModel(this, args);
    }
    if (fType == MuyuAneController && (selector == MuyuAnePrepare || selector == MuyuAneUnprepare || selector == MuyuAneDestroy)) {
        if (!__atomic_load_n(&fOpened, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
        if (auto *root = OSDynamicCast(ANEDriver, provider)) return root->control(this, selector, args);
    }
    if ((selector == MuyuAneProgramCreate || selector == MuyuAnePopulate) && !args->asyncWakePort &&
        fType == MuyuAneController && OSDynamicCast(ANEDriver, provider)) {
        if (!__atomic_load_n(&fOpened, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
        if (args->scalarInputCount || args->scalarOutputCount || args->structureInputDescriptor ||
            args->structureOutputDescriptor || args->structureOutputSize || !args->structureInput ||
            args->structureInputSize != sizeof(MuyuAneCreateRequest))
            return kIOReturnBadArgument;
        if (!aneBackendAvailable(provider, false)) return kIOReturnNotReady;
        MuyuAneCreateRequest request;
        memcpy(&request, args->structureInput, sizeof(request));
        if (!muyu_ane_create_ranges_valid(&request)) return kIOReturnBadArgument;
        return OSDynamicCast(ANEDriver, provider)->create(this, request, selector == MuyuAnePopulate);
    }
    if (auto *root = OSDynamicCast(ANEDriver, provider)) {
        if (fType == 1 && !__atomic_load_n(&fOpened, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
        const bool notify = fType == 1 && selector == MuyuAneExecute && args->asyncWakePort &&
            args->scalarInputCount == 1 && args->scalarInput && !args->scalarInput[0];
        OSAsyncReference64 completion = {};
        if (notify) {
            if (!args->asyncReference || args->asyncReferenceCount != 1) return kIOReturnBadArgument;
            IOLockLock(root->gate);
            if (fNotifying || !fCallback || !__atomic_load_n(&fOpened, __ATOMIC_ACQUIRE)) {
                IOReturn status = fNotifying ? kIOReturnBusy : kIOReturnBadArgument;
                IOLockUnlock(root->gate);
                return status;
            }
            fNotifying = true;
            const uint64_t callback = fCallback, refcon = fRefcon;
            IOLockUnlock(root->gate);
            // Preserve IOKit's reserved word, including the calling task's
            // message width. Starting with zero would truncate the callback.
            completion[0] = args->asyncReference[0];
            setAsyncReference64(completion, args->asyncWakePort, callback, refcon, fTask);
        }
        IOReturn rc = root->exchange(this, fType, selector, args);
        if (!rc && notify) {
            const auto *f = static_cast<const MuyuAneFrame *>(args->structureInput);
            io_user_reference_t words[MuyuAneCallbackWords];
            muyu_ane_completion_words(f->program, f->transaction, words);
            rc = sendAsyncResult64(completion, kIOReturnSuccess, words, MuyuAneCallbackWords);
        }
        if (notify) {
            IOLockLock(root->gate);
            fNotifying = false;
            IOLockUnlock(root->gate);
        }
        if (!rc && args->asyncWakePort) releaseAsyncReference64(args->asyncReference);
        return rc;
    }
    if (!device) return kIOReturnUnsupported;
    IOReturn status = device->exchange(this, fType, selector, args);
    if (status == kIOReturnSuccess && selector == MuyuAneExecute) {
        status = sendAsyncResult64(args->asyncReference, kIOReturnSuccess, nullptr, 0);
        if (status == kIOReturnSuccess) releaseAsyncReference64(args->asyncReference);
    }
    return status;
}

void H11ANEIn::disconnect(H11ANEInUserClient *client)
{
    IOLockLock(gate);
    queue.disconnectLocked(client, gate);
    IOLockUnlock(gate);
}

void MuyuAneQueue::disconnectLocked(H11ANEInUserClient *client, IOLock *gate)
{
    if (worker == client) {
        worker = nullptr;
        origin = {};
        if (phase == Running || phase == Writing || phase == Pending) {
            calls = 0;
            phase = Done;
        }
        IOLockWakeup(gate, &job, false);
    }
}

IOReturn H11ANEIn::exchange(H11ANEInUserClient *client, UInt32 type, UInt32 selector,
                            IOExternalMethodArguments *a)
{
    IOLockLock(gate);
    if (client->isInactive() || isInactive()) {
        IOLockUnlock(gate);
        return kIOReturnOffline;
    }
    return queue.exchangeLocked(client, type, selector, a, gate, false);
}

// Wait only on native submissions and loads. Worker replies, close and
// destroy must remain runnable while the active request is sleeping.
// Return with gate held so nobody can overtake the head before dispatch.
IOReturn ANEDriver::waitForTurnLocked(H11ANEInUserClient *client)
{
    auto &q = queue.admission;
    if (!__atomic_load_n(&client->fOpened, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
    if (isInactive() || client->isInactive()) return kIOReturnOffline;
    if (!owner) return kIOReturnNotReady;
    if (queue.phase == MuyuAneQueue::Idle && !q.count) return kIOReturnSuccess;
    MuyuAneWaiter waiter = {client, 0};
    if (!muyu_ane_enqueue(&q, &waiter)) return kIOReturnBusy;
    uint64_t deadline = 0;
    clock_interval_to_deadline(15000, kMillisecondScale, &deadline);
    IOReturn status = kIOReturnSuccess;
    while (!muyu_ane_turn(&q, &waiter, queue.phase == MuyuAneQueue::Idle)) {
        if (waiter.cancelled) { status = kIOReturnAborted; break; }
        int rc = IOLockSleepDeadline(gate, &q, deadline, THREAD_ABORTSAFE);
        if (rc == THREAD_INTERRUPTED) { status = kIOReturnAborted; break; }
        if (rc == THREAD_TIMED_OUT) { status = kIOReturnTimeout; break; }
    }
    muyu_ane_leave(&q, &waiter);
    // Even an admitted caller can reject an invalid frame without ever
    // entering Pending. Let the next waiter recheck under the same gate.
    if (q.count && queue.phase == MuyuAneQueue::Idle) IOLockWakeup(gate, &q, false);
    if (status) return status;
    if (isInactive() || client->isInactive()) return kIOReturnOffline;
    if (!__atomic_load_n(&client->fOpened, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
    return owner ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn ANEDriver::exchange(H11ANEInUserClient *client, UInt32 type, UInt32 selector,
                             IOExternalMethodArguments *a)
{
    // Snapshot user memory before acquiring the service gate.
    MuyuAneSignal signal = {};
    MuyuAneEventCounts counts = {};
    if (type == 1 && selector == MuyuAneExecute && a->scalarInputCount == 1 &&
        a->scalarInput && a->scalarInput[0] <= 1) {
        if (!a->asyncWakePort || a->structureInputDescriptor || !a->structureInput ||
            a->structureInputSize != 0xc50) return kIOReturnBadArgument;
        const auto *frame = static_cast<const MuyuAneFrame *>(a->structureInput);
        // Single-input, single-output tensors and the CJ sequence format
        // can carry an empty event list on synchronous submissions.
        if (a->scalarInput[0] && frame->events && (frame->inputs != 1 || frame->outputs != 1))
            return kIOReturnBadArgument;
        if (frame->events && ((frame->events & 7) || frame->events > UINT64_MAX-sizeof(counts) ||
            copyin(frame->events, &counts, sizeof(counts)))) return kIOReturnBadArgument;
        if (__atomic_load_n(&gControlLogs, __ATOMIC_RELAXED) <= 64u)
            IOLog("MuyuANE: events=%u waits=%u signals=%u proc=%u io=%u/%u symbols=%u/%u\n",
                  frame->events != 0,counts.waits,counts.signals,frame->procedure,frame->inputs,frame->outputs,
                  frame->symbols[0],frame->symbols[1]);
        if ((counts.waits || counts.signals) && (
            a->scalarInput[0] || !muyu_ane_single_signal(frame->events, counts) ||
            copyin(frame->events + MuyuAneSignalOffset, &signal, sizeof(signal)) ||
            !muyu_ane_signal_valid(signal))) return kIOReturnBadArgument;
    }
    IOLockLock(gate);
    auto fail = [&](IOReturn rc) { IOLockUnlock(gate); return rc; };
    if (client->isInactive() || isInactive()) return fail(kIOReturnOffline);
    Program *active = nullptr;
    if (type == MuyuAneWorker) {
        const bool observing = selector == MuyuAneObservedTake;
        const bool guarded = observing || selector == MuyuAneGuardedTake;
        const bool extended = guarded || selector == MuyuAneImageTake || selector == MuyuAneMultiTake;
        if ((selector == MuyuAneAutoTake || extended) && !owner && !a->asyncWakePort && !a->scalarInputCount &&
            !a->scalarOutputCount && !a->structureInputSize && !a->structureInputDescriptor &&
            !a->structureOutputDescriptor && a->structureOutput &&
            a->structureOutputSize == (observing ? sizeof(MuyuAneObservedDelivery) :
                                       extended ? sizeof(MuyuAneImageDelivery) : sizeof(MuyuAneAutoJob))) {
            owner = client;
            queue.automatic = true;
            queue.imageWorker = extended;
            queue.guarded = guarded;
            queue.observing = observing;
            if (observing) muyu_ane_traffic_reset(&traffic);
            queue.multi = guarded || selector == MuyuAneMultiTake;
        }
        if (client != owner) return fail(kIOReturnNotOpen);
        if (selector == MuyuAneReadTraffic) {
            if (!queue.observing || queue.worker != client) return fail(kIOReturnNotPermitted);
            if (a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount || a->structureInputSize ||
                a->structureInputDescriptor || a->structureOutputDescriptor ||
                !a->structureOutput || a->structureOutputSize != sizeof(traffic))
                return fail(kIOReturnBadArgument);
            if (queue.phase != MuyuAneQueue::Idle || !muyu_ane_traffic_idle(&traffic))
                return fail(kIOReturnBusy);
            memcpy(a->structureOutput,&traffic,sizeof(traffic));
            return fail(kIOReturnSuccess);
        }
        // The driver sets the slot in a load job before waking the worker.
        // Never index the table with a frame transaction supplied by a client.
        if (selector == MuyuAneLoadedCJ || selector == MuyuAneLoadedOrientation || selector == MuyuAneLoadedLatin || selector == MuyuAneLoadedImage || selector == MuyuAneLoaded ||
            selector == MuyuAneLoadedSpatial || selector == MuyuAneLoadedSpatialFP32) {
            if (queue.job.program || queue.job.transaction >= MuyuAneSlots)
                return fail(kIOReturnBadArgument);
            active = &incoming;
        }
        if (selector == MuyuAneLoadedCJ || selector == MuyuAneLoadedOrientation || selector == MuyuAneLoadedLatin) {
            if (!queue.multi || queue.worker != client || queue.phase != MuyuAneQueue::Running ||
                a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize ||
                a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput ||
                a->structureInputSize != sizeof(MuyuAneOrientReply)) return fail(kIOReturnBadArgument);
            const auto *reply = static_cast<const MuyuAneOrientReply *>(a->structureInput);
            if (reply->sequence != queue.job.sequence) return fail(kIOReturnNotFound);
            if (!reply->program || workerBound(reply->program) || !muyu_ane_key_valid(reply->key) ||
                memcmp(queue.load.key,reply->key,MuyuAneKeyBytes)) return fail(kIOReturnBadArgument);
            active->classes = selector == MuyuAneLoadedCJ ? 192 : selector == MuyuAneLoadedLatin ? 439 : 34;
            active->registration.program = reply->program;
            memcpy(active->registration.key,reply->key,MuyuAneKeyBytes);
            queue.phase = MuyuAneQueue::Done;
            IOLockWakeup(gate,&queue.job,false);
            return fail(kIOReturnSuccess);
        }
        if (selector == MuyuAneLoadedImage) {
            if (!queue.imageWorker || queue.worker != client || queue.phase != MuyuAneQueue::Running ||
                queue.job.program || a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount ||
                a->structureOutputSize || a->structureInputDescriptor || a->structureOutputDescriptor ||
                !a->structureInput || a->structureInputSize != sizeof(MuyuAneImageReply))
                return fail(kIOReturnBadArgument);
            const auto *reply = static_cast<const MuyuAneImageReply *>(a->structureInput);
            if (reply->sequence != queue.job.sequence) return fail(kIOReturnNotFound);
            if (!muyu_ane_image_reply_valid(&queue.load, reply)) return fail(kIOReturnBadArgument);
            if (workerBound(reply->program)) return fail(kIOReturnBadArgument);
            active->image = reply->layout;
            active->registration.program = reply->program;
            memcpy(active->registration.key, reply->key, sizeof(active->registration.key));
            queue.phase = MuyuAneQueue::Done;
            IOLockWakeup(gate, &queue.job, false);
            return fail(kIOReturnSuccess);
        }
        if (selector == MuyuAneLoaded || selector == MuyuAneLoadedSpatial ||
            selector == MuyuAneLoadedSpatialFP32) {
            const uint32_t dtype = selector == MuyuAneLoadedSpatialFP32 ? MuyuAneFP32 : MuyuAneFP16;
            const size_t expected = selector == MuyuAneLoaded ? sizeof(MuyuAneLoadedInfo) : sizeof(MuyuAneSpatialReply);
            if (!queue.automatic || queue.phase != MuyuAneQueue::Running || queue.job.program ||
                a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize ||
                a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput ||
                a->structureInputSize != expected) return fail(kIOReturnBadArgument);
            MuyuAneSpatialReply spatial = {{}, {1, 1}, {1, 1}};
            memcpy(&spatial, a->structureInput, expected);
            const auto &reply = spatial.base;
            if (reply.sequence != queue.job.sequence) return fail(kIOReturnNotFound);
            if (muyu_ane_load_valid(&queue.load, &reply) && !workerBound(reply.model.program) &&
                muyu_ane_typed_plane_bytes(reply.model.inputChannels, spatial.input, dtype) &&
                muyu_ane_typed_plane_bytes(reply.model.outputChannels, spatial.output, dtype)) {
                active->planeType = dtype;
                active->inputPlane = spatial.input;
                active->outputPlane = spatial.output;
                active->registration = reply.model;
                active->symbols = reply.names;
            }
            queue.phase = MuyuAneQueue::Done;
            IOLockWakeup(gate, &queue.job, false);
            return fail(kIOReturnSuccess);
        }
    } else {
        // A close may have won the gate after externalMethod checked it.
        if (type == 1 && !__atomic_load_n(&client->fOpened, __ATOMIC_ACQUIRE))
            return fail(kIOReturnNotOpen);
        if (type == 1 && selector == MuyuAneUnmapRequest) {
            if (a->asyncWakePort || a->structureInputDescriptor || a->structureOutputDescriptor ||
                a->scalarInputCount || a->scalarOutputCount || !a->structureInput ||
                a->structureInputSize != sizeof(MuyuAneMapRequestInfo) || a->structureOutputSize)
                return fail(kIOReturnBadArgument);
            const auto *map = static_cast<const MuyuAneMapRequestInfo *>(a->structureInput);
            if (client->fSequenceChannels) {
                uint32_t ids[3];
                unsigned proc;
                if (client->fMapped.program != map->program || !muyu_ane_sequence_map(map,ids,&proc,client->fSequenceChannels) ||
                    memcmp(ids,client->fMapped.ids,sizeof(ids))) return fail(kIOReturnNotFound);
                client->fSequenceChannels = 0;
            } else if (!muyu_ane_same_set(&client->fMapped, map)) return fail(kIOReturnNotFound);
            client->fMapped = {};
            return fail(kIOReturnSuccess);
        }
        if (type == 1 && selector == MuyuAneMapRequest) {
            static_assert(sizeof(MuyuAneMapRequestInfo) == 3112);
            if (!owner || !queue.imageWorker) return fail(kIOReturnNotReady);
            if (a->asyncWakePort || a->structureInputDescriptor || a->structureOutputDescriptor ||
                a->scalarInputCount != 1 || !a->scalarInput || a->scalarInput[0] != 1 || a->scalarOutputCount != 1 ||
                !a->scalarOutput || !a->structureInput || !a->structureOutput ||
                a->structureInputSize != sizeof(MuyuAneMapRequestInfo) ||
                a->structureOutputSize != sizeof(MuyuAneMapRequestInfo))
                return fail(kIOReturnBadArgument);
            const auto *map = static_cast<const MuyuAneMapRequestInfo *>(a->structureInput);
            active = lookup(map->program);
            if (!active || !active->controller || !active->prepared) return fail(kIOReturnNotReady);
            uint32_t ids[1 + MuyuAneImageOutputs] = {};
            unsigned proc = 0;
            const bool tensorPair = !active->classes && !active->image.outputs;
            if (tensorPair && !queue.guarded) return fail(kIOReturnUnsupported);
            const unsigned outputs = tensorPair ? 1 : active->image.outputs;
            if (!(active->classes ? muyu_ane_sequence_map(map,ids,&proc,active->classes) :
                  muyu_ane_map_order(map, outputs, ids))) return fail(kIOReturnBadArgument);

            // No IOSurface is DMA-mapped into CDSP. Only the worker's
            // private product banks cross that boundary. Preflight the
            // entire set here and re-acquire the surfaces at execution.
            OSDictionary *match = IOService::nameMatching("IOSurfaceRoot");
            IOService *root = match ? IOService::copyMatchingService(match) : nullptr;
            if (match) match->release();
            OSObject *refs[1 + MuyuAneImageOutputs] = {};
            bool ok = root && root->metaCast("IOSurfaceRoot") && !root->isInactive();
            for (unsigned i = 0; ok && i < map->count; ++i) {
                refs[i] = aneLookup(root, ids[i], current_task());
                const auto *tensor = i ? &active->image.output[i-1] : &active->image.input;
                const auto bytes = active->classes ? muyu_ane_orient_bytes(proc,i,active->classes) :
                    tensorPair ? muyu_ane_typed_plane_bytes(i ? active->registration.outputChannels :
                        active->registration.inputChannels, i ? active->outputPlane : active->inputPlane,
                        active->planeType) :
                    muyu_ane_image_bytes(tensor, !i);
                ok = refs[i] && bytes && aneBytes(refs[i]) >= bytes;
                for (unsigned j = 0; j < i; ++j) if (refs[i] == refs[j]) ok = false;
            }
            for (auto *ref : refs) if (ref) ref->release();
            if (root) root->release();
            if (!ok) return fail(kIOReturnBadArgument);
            if (client->fMapped.program && (client->fMapped.program != map->program ||
                client->fSequenceChannels != active->classes || client->fMapped.outputs != outputs ||
                memcmp(client->fMapped.ids,ids,sizeof(ids))))
                return fail(kIOReturnBusy);
            client->fSequenceChannels = active->classes;
            client->fMapped.program = map->program;
            client->fMapped.outputs = outputs;
            memcpy(client->fMapped.ids, ids, sizeof(ids));
            memmove(a->structureOutput, map, sizeof(*map));
            a->scalarOutput[0] = 0;
            return fail(kIOReturnSuccess);
        }
        if (type != 1 || selector != MuyuAneExecute) return fail(kIOReturnUnsupported);
        if (!owner) return fail(kIOReturnNotReady);
        if (!a->structureInput || a->structureInputSize != 0xc50 ||
            a->scalarInputCount != 1 || !a->scalarInput || a->scalarOutputCount ||
            a->structureOutputSize != 64 || !a->structureOutput) return fail(kIOReturnBadArgument);
        const auto *f = static_cast<const MuyuAneFrame *>(a->structureInput);
        // Resolve the program only after waiting. It may have been
        // destroyed or evicted while another client held the worker.
        IOReturn turn = waitForTurnLocked(client);
        if (turn) return fail(turn);
        active = lookup(f->program);
        if (!active) return fail(kIOReturnNotFound);
        if (!active->controller || !active->prepared) return fail(kIOReturnNotReady);
        if (__atomic_load_n(&gControlLogs, __ATOMIC_RELAXED) <= 64u)
            IOLog("MuyuANE: submit sync=%u bound=%u io=%u/%u proc=%u symbols=%u/%u events=%u\n",
                  a->scalarInput[0] == 1, f->program == active->registration.program, f->inputs, f->outputs,
                  f->procedure, f->symbols[0], f->symbols[1], f->events != 0);
        if (a->scalarInput[0] > 1) return fail(kIOReturnUnsupported);
        if (!active->image.outputs && !active->classes) {
            if ((!a->scalarInput[0] || f->events) && !queue.guarded) return fail(kIOReturnUnsupported);
        } else if (!a->scalarInput[0] && !signal.port && active->classes != MuyuAneCJChannels) {
            return fail(kIOReturnUnsupported);
        }
    }
    if (type == MuyuAneWorker)
        return queue.exchangeLocked(client, type, selector, a, gate, true);
    if (queue.phase != MuyuAneQueue::Idle) return fail(kIOReturnBusy);
    const auto *frame = static_cast<const MuyuAneFrame *>(a->structureInput);
    const bool notify = !a->scalarInput[0];
    const bool orient = active->classes;
    const bool cj = active->classes == MuyuAneCJChannels;
    const bool tensorPair = !orient && !active->image.outputs;
    uint32_t seqIds[3] = {};
    uint32_t ordered[MuyuAneImageOutputs] = {};
    if (!a->asyncWakePort || a->structureInputDescriptor || a->structureOutputDescriptor ||
        !(tensorPair ? muyu_ane_tensor_frame(frame,a->scalarInput[0],counts) :
          orient ? muyu_ane_sequence_frame(frame,active->classes,a->scalarInput[0],counts,seqIds) :
          notify ? muyu_ane_image_symbols(frame, active->image.outputs, ordered) :
          active->image.outputs ? muyu_ane_image_frame_ports(frame, active->image.outputs, ordered) : muyu_ane_frame_valid(frame)))
        return fail(kIOReturnBadArgument);
    const uint64_t session = client->fSession;
    uint64_t workerProgram = frame->program;
    if (queue.automatic) {
        workerProgram = bindLocked(*active, active->registration.key, active->asset, true);
        if (!workerProgram || client->fSession != session || client->isInactive() || !active->controller ||
            !active->prepared || active->registration.program != frame->program)
            return fail(kIOReturnNotReady);
    }
    OSObject *eventRef = nullptr;
    OSObject *event = nullptr;
    if (tensorPair) {
        if (client->fSequenceChannels || !muyu_ane_tensor_binding(&client->fMapped,frame))
            return fail(kIOReturnBadArgument);
    } else if (notify && (!cj || client->fMapped.program)) {
        if (orient ? (client->fSequenceChannels != active->classes || client->fMapped.program != frame->program ||
                       memcmp(client->fMapped.ids,seqIds,sizeof(seqIds))) :
            !muyu_ane_mapped_image_matches(&client->fMapped, frame, ordered))
            return fail(kIOReturnBadArgument);
    }
    if (notify && signal.port) {
        if (IOUserClient::copyObjectForPortNameInTask(current_task(), signal.port, &eventRef) != kIOReturnSuccess ||
            !eventRef) return fail(kIOReturnNotFound);
        if (!eventRef->metaCast("IOSurfaceSharedEventReference") || !(event = aneSharedEvent(eventRef))) {
            eventRef->release();
            return fail(kIOReturnBadArgument);
        }
    }
    OSDictionary *match = IOService::nameMatching("IOSurfaceRoot");
    IOService *root = match ? IOService::copyMatchingService(match) : nullptr;
    if (match) match->release();
    if (!root || !root->metaCast("IOSurfaceRoot") || root->isInactive()) {
        if (root) root->release();
        if (eventRef) eventRef->release();
        return fail(kIOReturnNotReady);
    }
    OSObject *input = aneLookup(root, orient ? seqIds[0] : frame->surfaces[0], current_task());
    if (orient || active->image.outputs) {
        const unsigned count = cj ? 1 : orient ? 2 : active->image.outputs;
        OSObject *outputs[MuyuAneImageOutputs] = {};
        bool valid = input && aneBytes(input) >= (orient ? muyu_ane_orient_bytes(frame->procedure,0,active->classes) :
                                              muyu_ane_image_bytes(&active->image.input, 1));
        for (unsigned i = 0; valid && i < count; ++i) {
            outputs[i] = aneLookup(root, orient ? seqIds[1+i] : ordered[i], current_task());
            valid = outputs[i] && outputs[i] != input &&
                    aneBytes(outputs[i]) >= (orient ? muyu_ane_orient_bytes(frame->procedure,1+i,active->classes) :
                                             muyu_ane_image_bytes(&active->image.output[i], 0));
            for (unsigned j = 0; j < i; ++j) if (outputs[i] == outputs[j]) valid = false;
        }
        IOReturn status;
        if (valid && queue.imageWorker && queue.worker) {
            queue.orientTag = orient ? frame->procedure+1 : 0;
            queue.imageCount = count;
            queue.surfaceRoot = root;
            queue.inputSurface = input;
            memcpy(queue.planes, outputs, sizeof(outputs));
            status = queue.exchangeLocked(client, type, selector, a, gate, true, workerProgram, notify, active->classes, counts);
        } else status = fail(kIOReturnBadArgument);
        for (unsigned i = 0; i < count; ++i) if (outputs[i]) outputs[i]->release();
        if (input) input->release();
        root->release();
        if (!status && event) aneSignalCompleted(event, signal.value);
        if (eventRef) eventRef->release();
        return status;
    }
    OSObject *output = aneLookup(root, frame->surfaces[1], current_task());
    IOReturn rc;
    const auto inSize = muyu_ane_typed_plane_bytes(active->registration.inputChannels, active->inputPlane, active->planeType);
    const auto outSize = muyu_ane_typed_plane_bytes(active->registration.outputChannels, active->outputPlane, active->planeType);
    if (input && output && input != output && inSize && outSize &&
        aneBytes(input) >= inSize && aneBytes(output) >= outSize) {
        queue.surfaceRoot = root;
        queue.inputSurface = input;
        queue.outputSurface = output;
        rc = queue.exchangeLocked(client, type, selector, a, gate, true, workerProgram, notify, 0, counts);
    } else {
        if (__atomic_load_n(&gControlLogs, __ATOMIC_RELAXED) <= 64u)
            IOLog("MuyuANE: surface sizes=%llu/%llu\n", input ? aneBytes(input) : 0ULL,
                  output ? aneBytes(output) : 0ULL);
        rc = fail(kIOReturnBadArgument);
    }
    if (input) input->release();
    if (output) output->release();
    root->release();
    if (!rc && event) aneSignalCompleted(event,signal.value);
    if (eventRef) eventRef->release();
    return rc;
}

// Called with the service lock held. Every exit releases it, including
// timeout, disconnect and invalid frames. The two services use separate queues.
IOReturn MuyuAneQueue::exchangeLocked(H11ANEInUserClient *client, UInt32 type, UInt32 selector,
                                     IOExternalMethodArguments *a, IOLock *gate, bool native, uint64_t workerProgram, bool notify,
                                     unsigned channels, MuyuAneEventCounts counts)
{
    auto finish = [&](IOReturn rc) { IOLockUnlock(gate); return rc; };
    if (a->structureInputDescriptor || a->structureOutputDescriptor || a->scalarOutputCount ||
        (a->scalarInputCount && (!native || type == MuyuAneWorker))) return finish(kIOReturnBadArgument);
    const bool async = a->asyncWakePort != MACH_PORT_NULL;
    uint64_t deadline = 0;
    clock_interval_to_deadline(type == MuyuAneWorker ? 1000 : 15000, kMillisecondScale, &deadline);
    if (type == MuyuAneWorker && !async) {
        const UInt32 take = observing ? (UInt32)MuyuAneObservedTake :
            guarded ? (UInt32)MuyuAneGuardedTake : multi ? (UInt32)MuyuAneMultiTake : imageWorker ? (UInt32)MuyuAneImageTake :
            (automatic ? (UInt32)MuyuAneAutoTake : (UInt32)MuyuAneTake);
        const size_t expected = observing ? sizeof(MuyuAneObservedDelivery) :
            imageWorker ? sizeof(MuyuAneImageDelivery) : (automatic ? sizeof(load) : sizeof(job));
        if (selector == take) {
            if (!a->structureOutput || a->structureOutputSize != expected ||
                a->structureInputSize)
                return finish(kIOReturnBadArgument);
            if (worker && worker != client) return finish(kIOReturnExclusiveAccess);
            worker = client;
            while (phase != Pending) {
                int rc = IOLockSleepDeadline(gate, &job, deadline, THREAD_ABORTSAFE);
                if (worker != client || rc == THREAD_INTERRUPTED) return finish(kIOReturnAborted);
                if (rc == THREAD_TIMED_OUT) return finish(kIOReturnTimeout);
            }
            if (automatic) memset(a->structureOutput, 0, expected);
            if (automatic && !job.program) {
                memcpy(a->structureOutput, &load, sizeof(load));
                phase = Running;
                return finish(kIOReturnSuccess);
            }
            if (imageCount) {
                if (!imageWorker || !native) return finish(kIOReturnBadArgument);
                MuyuAneImageJob payload = {job.sequence, job.program, job.transaction, imageCount, 0, {}};
                if (anePort(surfaceRoot, current_task(), inputSurface, &payload.input) == kIOReturnSuccess) {
                    for (unsigned i = 0; i < imageCount; ++i)
                        if (anePort(surfaceRoot, current_task(), planes[i], &payload.outputs[i]) != kIOReturnSuccess)
                            break;
                }
                // The receiver owns every exported right even on a partial transfer.
                auto *out = static_cast<MuyuAneImageDelivery *>(a->structureOutput);
                out->base.job = {job.sequence, job.program, job.transaction, 0, 0};
                out->base.key[0] = (char)orientTag;
                out->image = payload;
                phase = Running;
                return finish(kIOReturnSuccess);
            }
            MuyuAneJob delivery = job;
            if (native) {
                delivery.input = delivery.output = 0;
                // Even a partially delivered pair goes to the worker so it can
                // release its send right and complete the job with zero calls.
                if (anePort(surfaceRoot, current_task(), inputSurface, &delivery.input) == kIOReturnSuccess)
                    anePort(surfaceRoot, current_task(), outputSurface, &delivery.output);
            }
            memcpy(a->structureOutput, &delivery, sizeof(delivery));
            if (observing && native && guarded && muyu_ane_origin_valid(origin,&delivery))
                static_cast<MuyuAneObservedDelivery *>(a->structureOutput)->origin = origin;
            phase = Running;
            return finish(kIOReturnSuccess);
        }
        if (selector == MuyuAneBeginWrite) {
            if (!native || !a->structureInput || a->structureInputSize != sizeof(uint64_t) ||
                a->structureOutputSize) return finish(kIOReturnBadArgument);
            uint64_t sequence;
            memcpy(&sequence, a->structureInput, sizeof(sequence));
            if (worker != client || !muyu_ane_can_publish(&job, sequence, guarded, phase == Running))
                return finish(kIOReturnNotFound);
            phase = Writing;
            return finish(kIOReturnSuccess);
        }
        if (selector == MuyuAneFinish) {
            if (!a->structureInput || a->structureInputSize != sizeof(MuyuAneResult) || a->structureOutputSize)
                return finish(kIOReturnBadArgument);
            MuyuAneResult result;
            memcpy(&result, a->structureInput, sizeof(result));
            if (worker != client || !muyu_ane_can_finish(&job, &result, guarded,
                                                       phase == Running, phase == Writing))
                return finish(kIOReturnNotFound);
            calls = result.calls;
            phase = Done;
            IOLockWakeup(gate, &job, false);
            return finish(kIOReturnSuccess);
        }
    }
    if (selector != MuyuAneExecute || !async || type == MuyuAneWorker)
        return finish(kIOReturnUnsupported);
    if (!native && (!a->structureInput || a->structureInputSize != sizeof(MuyuAneFrame) || a->structureOutputSize ||
        !a->asyncReference || a->asyncReferenceCount < 3)) return finish(kIOReturnBadArgument);
    const auto *frame = static_cast<const MuyuAneFrame *>(a->structureInput);
    uint32_t seqIds[3];
    if (!(orientTag ? native && frame->procedure+1 == orientTag &&
          frame->inputs == imageCount &&
          muyu_ane_sequence_frame(frame,channels,a->scalarInput[0],counts,seqIds) :
          !imageCount && native ? muyu_ane_tensor_frame(frame, a->scalarInput[0], counts) :
          notify ? native && imageCount && muyu_ane_image_symbols(frame, imageCount, nullptr) :
          imageCount ? muyu_ane_image_frame_valid(frame, imageCount) : muyu_ane_frame_valid(frame)))
        return finish(kIOReturnBadArgument);
    if (!worker) return finish(kIOReturnNotReady);
    if (phase != Idle) return finish(kIOReturnBusy);
    job = {job.sequence + 1, workerProgram ? workerProgram : frame->program, frame->transaction, frame->surfaces[0], frame->surfaces[1]};
    origin = {};
    if (observing && guarded && native && !imageCount)
        origin = {job.sequence, (uint32_t)proc_selfpid(), (uint32_t)notify};
    phase = Pending;
    IOLockWakeup(gate, &job, false);
    IOReturn status = kIOReturnError;
    while (phase != Done) {
        int rc = IOLockSleepDeadline(gate, &job, deadline, THREAD_ABORTSAFE);
        if (rc == THREAD_INTERRUPTED || rc == THREAD_TIMED_OUT) {
            status = rc == THREAD_INTERRUPTED ? kIOReturnAborted : kIOReturnTimeout;
            break;
        }
    }
    // A writer that already won the gate has all surfaces locked. Give
    // it one bounded grace period for copies, unlocks and Finish. If the
    // deadline won first, no late BeginWrite can match the retired job.
    if (phase == Writing) {
        clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
        while (phase == Writing) {
            int rc = IOLockSleepDeadline(gate, &job, deadline, THREAD_UNINT);
            if (rc == THREAD_TIMED_OUT) break;
        }
    }
    if (phase == Done) status = calls ? kIOReturnSuccess : kIOReturnError;
    if (!status && native) {
        const uint64_t completion[8] = {frame->program, job.transaction, 0, 0, 0, 4, 0, 0};
        memcpy(a->structureOutput, completion, sizeof(completion));
    }
    surfaceRoot = nullptr;
    origin = {};
    inputSurface = outputSurface = nullptr;
    imageCount = orientTag = 0;
    memset(planes, 0, sizeof(planes));
    phase = Idle;
    if (admission.count) IOLockWakeup(gate, &admission, false);
    return finish(status);
}

IOReturn ANEDriver::disconnect(H11ANEInUserClient *client, bool closing)
{
    IOLockLock(gate);
    if (!__atomic_exchange_n(&client->fOpened, 0u, __ATOMIC_ACQ_REL) && closing) {
        IOLockUnlock(gate);
        return kIOReturnNotOpen;
    }
    ++client->fSession;
    client->fSequenceChannels = 0;
    client->fCallback = client->fRefcon = 0;
    if (queue.admission.count) {
        muyu_ane_cancel(&queue.admission, owner == client ? nullptr : client);
        IOLockWakeup(gate, &queue.admission, false);
    }
    queue.disconnectLocked(client, gate);
    client->fMapped = {};
    for (unsigned i = 0; i < MuyuAneHandles; ++i) {
        auto &slot = programs[i];
        if (owner == client || slot.controller == client) {
            if (owner == client || queue.automatic) discard(slot);
            else {
                slot.controller = nullptr;
                slot.populated = slot.prepared = false;
            }
        }
    }
    if (owner == client) {
        memset(&incoming, 0, sizeof(incoming));
        owner = nullptr;
        queue.automatic = queue.imageWorker = queue.multi = queue.guarded = false;
        queue.observing = false;
        queue.origin = {};
    }
    IOLockUnlock(gate);
    return kIOReturnSuccess;
}

IOReturn ANEDriver::registerModel(H11ANEInUserClient *client, IOExternalMethodArguments *a)
{
    if (a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount ||
        a->structureInputDescriptor || a->structureOutputDescriptor || a->structureOutputSize ||
        !a->structureInput || a->structureInputSize != sizeof(MuyuAneRegistration))
        return kIOReturnBadArgument;
    MuyuAneRegistration model;
    memcpy(&model, a->structureInput, sizeof(model));
    if (!model.program || !muyu_ane_key_valid(model.key) || !model.inputChannels ||
        model.inputChannels > 4096 || !model.outputChannels || model.outputChannels > 4096)
        return kIOReturnBadArgument;
    IOLockLock(gate);
    IOReturn rc = kIOReturnSuccess;
    if (isInactive() || client->isInactive()) rc = kIOReturnOffline;
    else if (owner) rc = kIOReturnExclusiveAccess;
    else {
        owner = client;
        programs[0].registration = model;
        programs[0].planeType = MuyuAneFP16;
        programs[0].inputPlane = programs[0].outputPlane = {1, 1};
    }
    IOLockUnlock(gate);
    return rc;
}

IOReturn ANEDriver::control(H11ANEInUserClient *client, UInt32 selector, IOExternalMethodArguments *a)
{
    static_assert(sizeof(MuyuAnePrepareInfo) == 56);
    const bool prepare = selector == MuyuAnePrepare;
    if (a->asyncWakePort || a->scalarInputCount || a->scalarOutputCount ||
        a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureInput ||
        a->structureInputSize != (selector == MuyuAneDestroy ? 16u : sizeof(MuyuAnePrepareInfo)) ||
        a->structureOutputSize != (prepare ? sizeof(MuyuAnePrepareInfo) : 0u) ||
        (prepare && !a->structureOutput)) return kIOReturnBadArgument;
    MuyuAnePrepareInfo info = {};
    memcpy(&info, a->structureInput, a->structureInputSize);
    IOLockLock(gate);
    IOReturn rc = kIOReturnSuccess;
    Program *slot = lookup(info.program);
    if (!owner || !slot || slot->controller != client || (!slot->populated && selector != MuyuAneDestroy))
        rc = kIOReturnNotFound;
    else if (prepare) {
        // Intermediate storage is local to the resident HMX graph.
        info.intermediate = 0;
        memcpy(a->structureOutput, &info, sizeof(info));
        slot->prepared = true;
    } else {
        slot->prepared = false;
        if (selector == MuyuAneDestroy) {
            slot->controller = nullptr;
            slot->populated = false;
            if (queue.automatic) discard(*slot);
        }
    }
    IOLockUnlock(gate);
    if (__atomic_load_n(&gControlLogs, __ATOMIC_RELAXED) <= 64u)
        IOLog("MuyuANE: control selector=%u result=%x\n", selector, rc);
    return rc;
}

// All slot selection and state changes run under gate.
ANEDriver::Program *ANEDriver::lookup(uint64_t program)
{
    if (program)
        for (unsigned i = 0; i < MuyuAneHandles; ++i)
            if (programs[i].registration.program == program) return &programs[i];
    return nullptr;
}

void ANEDriver::discard(Program &slot)
{
    for (auto &entry : cache)
        if (entry.handle == slot.registration.program) entry = {};
    memset(&slot, 0, sizeof(slot));
}

bool ANEDriver::workerBound(uint64_t id)
{
    if (!id || lookup(id)) return true;
    for (const auto &entry : cache)
        if (entry.worker == id) return true;
    return false;
}

// The queue serializes load and execute. Invalidate the victim before
// sleeping: even a timed-out load may already have replaced the graph.
uint64_t ANEDriver::bindLocked(Program &slot, const char *key, const char *asset, bool reload)
{
    const uint64_t handle = slot.registration.program;
    const unsigned i = queue.multi ? muyu_ane_resident_slot(cache, handle) : 0;
    auto &entry = cache[i];
    if (reload && handle && entry.handle == handle) {
        entry.used = ++useClock;
        return entry.worker;
    }
    entry = {};
    if (!loadLocked(i, key, asset)) return 0;
    const uint64_t worker = incoming.registration.program;
    if (reload) {
        // Destroy or disconnect can run while waiting. Never resurrect a
        // dead handle or accept a changed tensor contract on a cache miss.
        incoming.registration.program = handle;
        if (!handle || !slot.controller || !slot.prepared ||
            memcmp(&slot.registration, &incoming.registration, sizeof(slot.registration)) ||
            memcmp(&slot.symbols, &incoming.symbols, sizeof(slot.symbols)) ||
            memcmp(&slot.image, &incoming.image, sizeof(slot.image)) ||
            slot.classes != incoming.classes || slot.planeType != incoming.planeType ||
            memcmp(&slot.inputPlane, &incoming.inputPlane, sizeof(slot.inputPlane)) ||
            memcmp(&slot.outputPlane, &incoming.outputPlane, sizeof(slot.outputPlane)) ||
            strcmp(slot.asset, incoming.asset)) return 0;
    } else {
        slot = incoming;
    }
    entry = {slot.registration.program, worker, ++useClock};
    return worker;
}

bool ANEDriver::loadLocked(unsigned index, const char *key, const char *asset)
{
    if (!owner || !queue.automatic || index >= MuyuAneSlots ||
        queue.phase != MuyuAneQueue::Idle) return false;
    auto &slot = incoming;
    memset(&slot, 0, sizeof(slot));
    strlcpy(slot.asset, asset, sizeof(slot.asset));
    queue.load = {};
    queue.job = {queue.job.sequence + 1, 0, index, 0, 0};
    queue.load.job = queue.job;
    memcpy(queue.load.key, key, sizeof(queue.load.key));
    strlcpy(queue.load.asset, asset, sizeof(queue.load.asset));
    queue.phase = MuyuAneQueue::Pending;
    IOLockWakeup(gate, &queue.job, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
    while (queue.phase != MuyuAneQueue::Done) {
        int rc = IOLockSleepDeadline(gate, &queue.job, deadline, THREAD_ABORTSAFE);
        if (rc == THREAD_INTERRUPTED || rc == THREAD_TIMED_OUT) break;
    }
    const bool ok = queue.phase == MuyuAneQueue::Done && owner && slot.registration.program &&
                    !memcmp(slot.registration.key, queue.load.key, sizeof(slot.registration.key));
    if (!ok) memset(&slot, 0, sizeof(slot));
    queue.phase = MuyuAneQueue::Idle;
    if (queue.admission.count) IOLockWakeup(gate, &queue.admission, false);
    queue.load = {};
    return ok;
}

IOReturn ANEDriver::create(H11ANEInUserClient *client, const MuyuAneCreateRequest &request, bool populate)
{
    if (request.inputBytes != MuyuAneCreateBytes || request.outputBytes != MuyuAneCreateResultBytes)
        return kIOReturnUnsupported;
    IOLockLock(gate);
    const uint64_t session = client->fSession;
    const bool available = owner != nullptr;
    IOLockUnlock(gate);
    if (!available) return kIOReturnUnsupported;
    auto *bytes = static_cast<uint8_t *>(IOMallocData(MuyuAneCreateBytes));
    if (!bytes) return kIOReturnNoMemory;
    char key[MuyuAneKeyBytes];
    const int error = copyin(request.input, bytes, MuyuAneCreateBytes);
    const bool parsed = !error && muyu_ane_model_key(bytes, MuyuAneCreateBytes, key);
    if (!parsed) {
        IOFreeData(bytes, MuyuAneCreateBytes);
        return error ? kIOReturnBadArgument : kIOReturnUnsupported;
    }
    static_assert(sizeof(MuyuAneCreateInfo) == MuyuAneCreateResultBytes);
    MuyuAneCreateInfo result = {}, info = {};
    if (populate && copyin(request.output, &info, sizeof(info))) {
        IOFreeData(bytes, MuyuAneCreateBytes);
        return kIOReturnBadArgument;
    }
    IOLockLock(gate);
    MuyuAneRegistration model = {};
    MuyuAneNames names = {};
    MuyuAneSpatial in = {}, out = {};
    unsigned orientation = 0;
    uint32_t dtype = 0, count = 0;
    const char *asset = reinterpret_cast<const char *>(bytes + MuyuAneCreatePath);
    Program *slot = nullptr;
    IOReturn turn = client->fSession == session ? waitForTurnLocked(client) : kIOReturnAborted;
    if (turn) {
        IOLockUnlock(gate);
        IOFreeData(bytes, MuyuAneCreateBytes);
        return turn;
    }
    if (owner && queue.phase == MuyuAneQueue::Idle) {
        if (populate) slot = lookup(info.program);
        else if (!queue.automatic) slot = &programs[0];
        else {
            const unsigned limit = queue.multi ? MuyuAneHandles : 1;
            for (unsigned i = 0; i < limit; ++i) {
                if (programs[i].controller) continue;
                if (bindLocked(programs[i], key, asset, false)) {
                    if (client->isInactive() || client->fSession != session) discard(programs[i]);
                    else slot = &programs[i];
                }
                break;
            }
        }
    }
    if (slot && owner && !client->isInactive() && (!slot->controller || slot->controller == client) &&
        !memcmp(slot->registration.key, key, sizeof(key)) &&
        (!queue.automatic || !strcmp(slot->asset, asset))) {
        orientation = slot->classes;
        count = slot->image.outputs;
        model = slot->registration;
        names = slot->symbols;
        dtype = slot->planeType;
        in = slot->inputPlane;
        out = slot->outputPlane;
        // Reserve across the two calls so another create cannot reuse it.
        if (queue.automatic && !populate) slot->controller = client;
    }
    result.program = model.program;
    IOLockUnlock(gate);
    IOFreeData(bytes, MuyuAneCreateBytes);
    if (__atomic_load_n(&gControlLogs, __ATOMIC_RELAXED) <= 64u)
        IOLog("MuyuANE: ProgramCreate parsed=%u bound=%u\n", parsed ? 1u : 0u, result.program ? 1u : 0u);
    if (!result.program) return kIOReturnUnsupported;
    const bool cj = orientation == MuyuAneCJChannels;
    result.inputs = cj ? (uint32_t)MuyuAneCJCount : orientation ? 2*MuyuAneOrientCount : 1;
    result.procedures = cj ? (uint32_t)MuyuAneCJCount : orientation ? (uint32_t)MuyuAneOrientCount : 1u;
    result.outputs = cj ? (uint32_t)MuyuAneCJCount : orientation ? (uint32_t)MuyuAneOrientCount : count ? count : 1u;
    if (populate) {
        static_assert(sizeof(MuyuAneProgramTable) == 4200);
        const size_t tableBytes = cj ? muyu_ane_cj_table_size() : orientation ? muyu_ane_orient_table_size() : count ? muyu_ane_image_table_size(count) : sizeof(MuyuAneProgramTable);
        if (info.program != model.program ||
            info.inputs != result.inputs || info.outputs != result.outputs || info.procedures != result.procedures ||
            info.tableBytes != tableBytes) return kIOReturnBadArgument;
        MuyuAneCreateRequest ranges = {request.input, request.inputBytes, info.table, info.tableBytes};
        if (!muyu_ane_create_ranges_valid(&ranges)) return kIOReturnBadArgument;
        ranges.input = request.output;
        ranges.inputBytes = request.outputBytes;
        if (!muyu_ane_create_ranges_valid(&ranges)) return kIOReturnBadArgument;
        auto *table = static_cast<MuyuAneProgramTable *>(IOMallocData(tableBytes));
        if (!table) return kIOReturnNoMemory;
        bool ok;
        if (cj) ok = muyu_ane_cj_table(table,tableBytes);
        else if (orientation) ok = muyu_ane_orient_table(table,tableBytes,orientation);
        else if (count) {
            IOLockLock(gate);
            ok = owner && slot->registration.program == model.program && slot->image.outputs == count &&
                 muyu_ane_image_table(table, tableBytes, &slot->image);
            IOLockUnlock(gate);
        } else ok = muyu_ane_program_table(table, &model) &&
                  muyu_ane_typed_plane_info(&table->input, model.inputChannels, in, dtype) &&
                  muyu_ane_typed_plane_info(&table->output, model.outputChannels, out, dtype);
        if (ok && !orientation && !count && names.input[0]) {
            strlcpy(table->input.name, names.input, sizeof(table->input.name));
            strlcpy(table->output.name, names.output, sizeof(table->output.name));
            strlcpy(table->procedure.name, names.procedure, sizeof(table->procedure.name));
        }
        ok = ok && !copyout(table, info.table, tableBytes);
        IOFreeData(table, tableBytes);
        if (!ok) return kIOReturnBadArgument;
        IOLockLock(gate);
        const bool live = owner && client->fSession == session && slot->registration.program == model.program &&
                          (!slot->controller || slot->controller == client) && !client->isInactive();
        if (live) {
            slot->controller = client;
            slot->populated = true;
        }
        IOLockUnlock(gate);
        return live ? kIOReturnSuccess : kIOReturnNotFound;
    }
    if (!copyout(&result, request.output, sizeof(result))) return kIOReturnSuccess;
    IOLockLock(gate);
    if (queue.automatic && slot->registration.program == model.program && !slot->populated)
        discard(*slot);
    IOLockUnlock(gate);
    return kIOReturnBadArgument;
}

void ANEDriver::free()
{
    if (programs) IODelete(programs, Program, MuyuAneHandles);
    if (gate) IOLockFree(gate);
    super::free();
}

bool ANEDriver::start(IOService *provider)
{
    if (!super::start(provider)) return false;
    gate = IOLockAlloc();
    if (!gate) return false;
    programs = IONewZero(Program, MuyuAneHandles);
    if (!programs) return false;
    publishAneProperties(this, "ANEDriver");
    return true;
}

void ANEDriver::stop(IOService *provider)
{
    super::stop(provider);
}

IOReturn ANEDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler)
{
    return makeAneUserClient(owningTask, securityID, type, properties, this, handler);
}

IOReturn ANEDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  IOUserClient **handler)
{
    return makeAneUserClient(owningTask, securityID, type, nullptr, this, handler);
}

bool H11ANEIn::start(IOService *provider)
{
    if (!super::start(provider)) return false;
    gate = IOLockAlloc();
    if (!gate) return false;
    setProperty("muyu-ane-frame-version", 1ULL, 32);
    publishAneProperties(this, "H11ANEIn");
    return true;
}

void H11ANEIn::stop(IOService *provider)
{
    super::stop(provider);
}

IOReturn H11ANEIn::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler)
{
    return makeAneUserClient(owningTask, securityID, type, properties, this, handler);
}

IOReturn H11ANEIn::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 IOUserClient **handler)
{
    return makeAneUserClient(owningTask, securityID, type, nullptr, this, handler);
}

void H11ANEIn::free()
{
    if (gate) IOLockFree(gate);
    super::free();
}
