// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuCdsp.h: Internal XNU IOKit interface shared by MuyuCdsp.cpp and
// MuyuCdspUserClient.cpp for SM8635 ("muyu") CDSP/NPU bring-up.
#ifndef MUYU_CDSP_H
#define MUYU_CDSP_H

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <stdint.h>

#include "MuyuCdspAbi.h"
#include "MuyuCdspBoard.h"
#include "MuyuCdspCore.h"
#include "MuyuCdspPowerPolicy.h"
#include "MuyuCdspRuntime.h"
#include "MuyuCdspSmmu.h"

struct MuyuCdspRuntimeState;
class MuyuCdspUserClient;

struct MuyuCdspDmaBacking {
    IOMemoryDescriptor *desc;
    uint32_t            cb_reg;
    uint32_t            iova32;
    uint64_t            aligned_size;
    uint32_t            hw_generation;
    uint8_t             prepared;
    uint8_t             imported;
    uint8_t             coherent;
    uint8_t             reserved;
};

class MuyuCdsp : public IOService {
    OSDeclareDefaultStructors(MuyuCdsp)

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn setPowerState(unsigned long powerStateOrdinal,
                           IOService *whatDevice) override;

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;

    // UserClient bridge operations (serialized internally by fLock)
    void registerUserClient(MuyuCdspClientState *clientState);
    IOReturn dispatchUserClient(MuyuCdspClientState *clientState,
                                task_t clientTask,
                                uint32_t selector,
                                const void *inBuf, size_t inSize,
                                void *outBuf, size_t *outSize);
    void teardownUserClient(MuyuCdspClientState *clientState);
    IOMemoryDescriptor *copyClientBuffer(MuyuCdspClientState *clientState,
                                         uint32_t cpuToken);

    // Hardware/SMMU callbacks invoked by MuyuCdspUserClient & runtime helpers
    int  allocClientDma(task_t clientTask, uint32_t ctxId, uint32_t cbReg,
                        uint32_t flags, uint64_t userVa, uint32_t iova32,
                        uint64_t alignedSize, void **outCookie);
    void freeClientDma(uint32_t ctxId, uint32_t cbReg, uint32_t iova32,
                       uint64_t alignedSize, void *cookie);
    int  executeClientInvoke(MuyuCdspClientState *clientState,
                             task_t clientTask,
                             const MuyuCdspInvokeIn *in,
                             MuyuCdspInvokeOut *out);
    int  dspInitAttach(MuyuCdspClientState *clientState,
                       uint32_t ctxId, uint32_t pdMode,
                       int32_t clientId, uint32_t cbReg,
                       int32_t *outDspRet);
    int  dspInitCreate(MuyuCdspClientState *clientState,
                       task_t clientTask,
                       uint32_t ctxId, int32_t clientId, uint32_t cbReg,
                       const MuyuCdspInitCreateIn *in,
                       void **outShellCookie, uint32_t *outShellIova32,
                       uint64_t *outShellAligned,
                       void **outInitmemCookie, uint32_t *outInitmemIova32,
                       uint64_t *outInitmemAligned,
                       int32_t *outDspRet);
    void dspInitRelease(MuyuCdspClientState *clientState,
                        uint32_t ctxId, uint32_t pdMode,
                        int32_t clientId, uint32_t cbReg);
    int  dspMemMap(MuyuCdspClientState *clientState,
                   uint32_t ctxId, uint32_t pdMode,
                   int32_t clientId, uint32_t cbReg, uint32_t bufId,
                   uint32_t flags, uint64_t dspIova, uint64_t alignedSize,
                   uint64_t *outDspVaddr, int32_t *outDspRet);
    void dspMemUnmap(MuyuCdspClientState *clientState,
                     uint32_t ctxId, uint32_t pdMode,
                     int32_t clientId, uint32_t cbReg, uint32_t bufId,
                     uint64_t dspVaddr, uint64_t alignedSize);
    int  applyRailBatch(const MuyuCdspRailBatch *batch, const char *why, bool quiet = false);

private:
    static void workerEntry(void *self, wait_result_t waitResult);
    void workerMain();
    void bringupPipeline();
    void teardownHardware(bool forSleep);
    void publishDiagnostics();
    void wakeWorker(uint32_t eventBits);
    void sleepWorkerMs(uint32_t ms);
    bool stopRequested() const;

    bool resolveRuntimeBoard();
    bool waitVpuReadyGate(MuyuCdspRailBatch *outStartupRails);
    bool setQmpLoadState(bool on, const char *why);
    void applyProxyInterconnects(bool enable, const char *why, bool quiet = false);
    void assignGlobalSyncRegion();
    bool runPasBringup(int32_t *outDtbRc, int32_t *outCdspRc, const MuyuCdspRailBatch *reassertRails);
    void shutdownPasIfOwned();
    bool setupSmp2pAndIpcc();
    bool setupGlinkTransport();
    bool setupComputeSmmu();
    void teardownComputeSmmu();
    void serviceSmp2p();
    void serviceGlink(bool allowTxVersion);
    void logGlinkDiagnostics(const char *tag);
    void reserveCtrlIovaForCtxLocked(uint32_t ctxId);
    int  acquireInvokeBusyLocked(MuyuCdspClientState *clientState, uint32_t timeoutMs, bool allowClosing);
    void releaseInvokeBusyLocked();
    int  sendPackedControlLocked(uint32_t ctxId, const MuyuCdspMsg &msg, uint32_t alignedSize,
                                 uint32_t timeoutMs, bool onWorkerThread, int32_t *outDspRet);
    void probeDspCapabilities();
    int  waitInvokeReply(uint64_t txCtx, uint32_t timeoutMs, int32_t *outDspRet);
    int  mapPagesOnCb(uint32_t cbReg, uint32_t iova32, IOMemoryDescriptor *desc,
                      uint64_t alignedSize, bool coherent);
    void unmapPagesOnCb(uint32_t cbReg, uint32_t iova32, uint64_t alignedSize);
    void wakeAllInvokeWaiters();
    void waitInvokeBusyDrainLocked(uint32_t timeoutMs);
    void invalidateAllClientsLocked();
    void unlinkClientLocked(MuyuCdspClientState *clientState);

    IOReturn openUserClient(task_t owningTask, void *securityID, UInt32 type,
                            OSDictionary *properties, IOUserClient **handler);

    IOLock               *fLock;
    MuyuCdspRuntimeState *fRt;
};

class MuyuCdspUserClient : public IOUserClient {
    OSDeclareDefaultStructors(MuyuCdspUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override;

    IOReturn clientMemoryForType(UInt32 type,
                                 IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;

private:
    MuyuCdsp *retainOwner();
    void      releaseOwnerAndTeardown();

    IOLock              *fClientLock;
    MuyuCdsp            *fOwner;
    task_t               fTask;
    MuyuCdspClientState *fState;
};

#endif /* MUYU_CDSP_H */
