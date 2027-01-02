// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuCdspUserClient.cpp: Clean-room IOUserClient subclass for MuyuCdsp
// dispatching the MuyuCdspAbi.h FastRPC ABI with strict bounds checks,
// per-client DMA buffer ownership, and guaranteed teardown on process exit.
#include "MuyuCdsp.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/libkern.h>
#include <string.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(MuyuCdspUserClient, IOUserClient)

namespace {

// Expected exact struct sizes for each selector in MuyuCdspAbi.h
struct SelectorSpec {
    uint32_t inSize;
    uint32_t outSize;
};

constexpr SelectorSpec kSelectorSpecs[MuyuCdspMethodCount] = {
    /* 0: MuyuCdspMethodStatus     */ { 0u,                                  sizeof(MuyuCdspStatus)        },
    /* 1: MuyuCdspMethodStats      */ { 0u,                                  sizeof(MuyuCdspStats)         },
    /* 2: MuyuCdspMethodInitAttach */ { sizeof(MuyuCdspInitAttachIn),        sizeof(MuyuCdspInitAttachOut) },
    /* 3: MuyuCdspMethodInitCreate */ { sizeof(MuyuCdspInitCreateIn),        sizeof(MuyuCdspInitCreateOut) },
    /* 4: MuyuCdspMethodMmap       */ { sizeof(MuyuCdspMmapIn),              sizeof(MuyuCdspMmapOut)       },
    /* 5: MuyuCdspMethodMunmap     */ { sizeof(MuyuCdspMunmapIn),            sizeof(MuyuCdspMunmapOut)     },
    /* 6: MuyuCdspMethodInvoke     */ { sizeof(MuyuCdspInvokeIn),            sizeof(MuyuCdspInvokeOut)     },
    /* 7: MuyuCdspMethodPerfVote   */ { sizeof(MuyuCdspPerfVoteIn),          0u                            },
    /* 8: MuyuCdspMethodClose      */ { sizeof(MuyuCdspCloseIn),             sizeof(MuyuCdspCloseOut)      },
};

}  // namespace

bool MuyuCdspUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                      OSDictionary *properties)
{
    if (!securityID ||
        IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        return false;
    }
    if (!super::initWithTask(owningTask, securityID, type, properties)) return false;

    fClientLock = IOLockAlloc();
    fState      = static_cast<MuyuCdspClientState *>(IOMallocData(sizeof(MuyuCdspClientState)));
    if (!fClientLock || !fState) {
        if (fState) { IOFreeData(fState, sizeof(MuyuCdspClientState)); fState = nullptr; }
        if (fClientLock) { IOLockFree(fClientLock); fClientLock = nullptr; }
        return false;
    }
    muyu_cdsp_client_state_init(fState);
    fOwner = nullptr;
    fTask  = owningTask;
    return true;
}

bool MuyuCdspUserClient::start(IOService *provider)
{
    MuyuCdsp *owner = OSDynamicCast(MuyuCdsp, provider);
    if (!owner || !fClientLock || !fState || !super::start(provider)) return false;

    owner->retain();
    owner->registerUserClient(fState);
    IOLockLock(fClientLock);
    fOwner = owner;
    IOLockUnlock(fClientLock);
    return true;
}

MuyuCdsp *MuyuCdspUserClient::retainOwner()
{
    if (!fClientLock) return nullptr;
    IOLockLock(fClientLock);
    MuyuCdsp *owner = fOwner;
    if (owner) owner->retain();
    IOLockUnlock(fClientLock);
    return owner;
}

void MuyuCdspUserClient::releaseOwnerAndTeardown()
{
    if (!fClientLock) return;
    IOLockLock(fClientLock);
    MuyuCdsp *owner = fOwner;
    fOwner = nullptr;
    IOLockUnlock(fClientLock);

    if (owner) {
        if (fState) {
            owner->teardownUserClient(fState);
        }
        owner->release();
    }
}

IOReturn MuyuCdspUserClient::clientClose()
{
    releaseOwnerAndTeardown();
    terminate();
    return kIOReturnSuccess;
}

void MuyuCdspUserClient::stop(IOService *provider)
{
    releaseOwnerAndTeardown();
    super::stop(provider);
}

void MuyuCdspUserClient::free()
{
    releaseOwnerAndTeardown();
    if (fState) {
        IOFreeData(fState, sizeof(MuyuCdspClientState));
        fState = nullptr;
    }
    if (fClientLock) {
        IOLockFree(fClientLock);
        fClientLock = nullptr;
    }
    fTask = nullptr;
    super::free();
}

IOReturn MuyuCdspUserClient::externalMethod(uint32_t selector,
                                            IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *,
                                            OSObject *,
                                            void *)
{
    if (!args || selector >= MuyuCdspMethodCount) return kIOReturnBadArgument;
    if (args->scalarInputCount != 0u || args->scalarOutputCount != 0u) {
        return kIOReturnBadArgument;
    }

    const SelectorSpec &spec = kSelectorSpecs[selector];

    // Reject OOL descriptor mismatches and verify exact struct input/output sizes
    if (spec.inSize == 0u) {
        if (args->structureInputSize != 0u || args->structureInputDescriptor != nullptr) {
            return kIOReturnBadArgument;
        }
    } else {
        if (!args->structureInput || args->structureInputSize != spec.inSize) {
            return kIOReturnBadArgument;
        }
    }

    if (spec.outSize == 0u) {
        if (args->structureOutputSize != 0u || args->structureOutputDescriptor != nullptr) {
            return kIOReturnBadArgument;
        }
    } else {
        if (!args->structureOutput || args->structureOutputSize < spec.outSize) {
            return kIOReturnBadArgument;
        }
    }

    MuyuCdsp *owner = retainOwner();
    if (!owner || !fState) {
        if (owner) owner->release();
        return kIOReturnNotReady;
    }

    size_t outSize = spec.outSize;
    const IOReturn ret = owner->dispatchUserClient(
        fState,
        fTask,
        selector,
        spec.inSize ? args->structureInput : nullptr,
        spec.inSize,
        spec.outSize ? args->structureOutput : nullptr,
        spec.outSize ? &outSize : nullptr);

    if (ret == kIOReturnSuccess && spec.outSize > 0u) {
        args->structureOutputSize = static_cast<uint32_t>(outSize);
    }

    owner->release();
    return ret;
}

IOReturn MuyuCdspUserClient::clientMemoryForType(UInt32 type,
                                                 IOOptionBits *options,
                                                 IOMemoryDescriptor **memory)
{
    if (!memory || type == 0u) return kIOReturnBadArgument;
    *memory = nullptr;

    MuyuCdsp *owner = retainOwner();
    if (!owner || !fState) {
        if (owner) owner->release();
        return kIOReturnNotReady;
    }

    IOMemoryDescriptor *desc = owner->copyClientBuffer(fState, type);
    owner->release();
    if (!desc) return kIOReturnNotFound;

    if (options) *options = 0;
    *memory = desc;
    return kIOReturnSuccess;
}
