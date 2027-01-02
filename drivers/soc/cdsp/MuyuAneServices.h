// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuAneServices.h: Clean-room ANEDriver/H11ANEIn IORegistry nubs for MuyuCdsp.
#ifndef MUYU_ANE_SERVICES_H
#define MUYU_ANE_SERVICES_H

#include "MuyuAneProgram.h"
#include "MuyuAneTraffic.h"
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class H11ANEInUserClient : public IOUserClient {
    OSDeclareDefaultStructors(H11ANEInUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override;

private:
    friend class ANEDriver;
    IOReturn performMethod(IOService *provider, uint32_t selector, IOExternalMethodArguments *args);
    MuyuAneSurfaceSet fMapped = {}; // protected by ANEDriver::gate
    unsigned fSequenceChannels = 0;
    task_t fTask = nullptr;
    UInt32 fType = 0;
    UInt32 fOpened = 0;
    uint64_t fSession = 0; // gate protected, invalidated on close
    bool fNotifying = false; // gate protects callback registration through delivery
    uint64_t fCallback = 0, fRefcon = 0; // user tokens, never called in kernel
};

struct MuyuAneQueue {
    enum { Idle, Pending, Running, Writing, Done } phase = Idle;
    MuyuAneAdmission admission = {};
    MuyuAneJob job = {};
    MuyuAneAutoJob load = {};
    bool automatic = false, imageWorker = false, multi = false, guarded = false;
    bool observing = false;
    MuyuAneOrigin origin = {};
    unsigned imageCount = 0, orientTag = 0;
    OSObject *planes[MuyuAneImageOutputs] = {};
    IOService *surfaceRoot = nullptr;
    OSObject *inputSurface = nullptr, *outputSurface = nullptr;
    uint64_t calls = 0;
    H11ANEInUserClient *worker = nullptr;
    void disconnectLocked(H11ANEInUserClient *client, IOLock *gate);
    IOReturn exchangeLocked(H11ANEInUserClient *client, UInt32 type, UInt32 selector,
                            IOExternalMethodArguments *args, IOLock *gate, bool native, uint64_t workerProgram = 0, bool notify = false,
                            unsigned channels = 0, MuyuAneEventCounts counts = {});
};

class ANEDriver : public IOService {
    OSDeclareDefaultStructors(ANEDriver)
    friend class H11ANEInUserClient;
    IOLock *gate = nullptr;
    H11ANEInUserClient *owner = nullptr;
    MuyuAneTraffic traffic = {};
    struct Program {
        MuyuAneRegistration registration;
        MuyuAneNames symbols;
        MuyuAneImageLayout image;
        char asset[sizeof(MuyuAneAutoJob::asset)];
        uint32_t planeType;
        MuyuAneSpatial inputPlane, outputPlane;
        H11ANEInUserClient *controller;
        bool populated, prepared;
        unsigned classes; // zero for non-sequence graphs
    };
    Program *programs = nullptr;
    Program incoming = {};
    MuyuAneResident cache[MuyuAneSlots] = {};
    uint64_t useClock = 0;
    IOReturn waitForTurnLocked(H11ANEInUserClient *client);
    void discard(Program &slot);
    bool workerBound(uint64_t id);
    uint64_t bindLocked(Program &slot, const char *key, const char *asset, bool reload);
    Program *lookup(uint64_t program);
    bool loadLocked(unsigned slot, const char *key, const char *asset);
    IOReturn disconnect(H11ANEInUserClient *client, bool closing = false);
    IOReturn registerModel(H11ANEInUserClient *client, IOExternalMethodArguments *args);
    MuyuAneQueue queue;
    IOReturn exchange(H11ANEInUserClient *client, UInt32 type, UInt32 selector,
                      IOExternalMethodArguments *args);
    IOReturn create(H11ANEInUserClient *client, const MuyuAneCreateRequest &request, bool populate);
    IOReturn control(H11ANEInUserClient *client, UInt32 selector, IOExternalMethodArguments *args);
    void free() override;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;
};

class H11ANEIn : public IOService {
    OSDeclareDefaultStructors(H11ANEIn)

    friend class H11ANEInUserClient;
    IOLock *gate = nullptr;
    MuyuAneQueue queue;
    void disconnect(H11ANEInUserClient *client);
    IOReturn exchange(H11ANEInUserClient *client, UInt32 type, UInt32 selector,
                      IOExternalMethodArguments *args);
    void free() override;

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;
};

#endif /* MUYU_ANE_SERVICES_H */
