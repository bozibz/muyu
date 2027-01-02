// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stand-in for AppleSEPManager, linked into ARMPlatformStandIn (scripts/kc-build.py "stands_in_for"). AppleCredentialManager,
// which LocalAuthentication needs for every credential context, lists AppleSEPManager as a library. AppleSEPManager drives
// the Secure Enclave mailbox, which this SoC does not have, and it cannot be linked against the source-built kernel. The
// collection's AppleCredentialManager references three of its symbols, all on the path that waits for the Enclave's
// endpoint service: two classes (OSDynamicCast) and the endpoint lookup. With acm_fastsim=1 that path never runs. So the
// stand-in gives what a missing Enclave gives: classes no object belongs to and no endpoint.
#include <IOKit/IOService.h>

class AppleSEPEndpoint : public OSObject {
    OSDeclareDefaultStructors(AppleSEPEndpoint)
};
OSDefineMetaClassAndStructors(AppleSEPEndpoint, OSObject)

class AppleSEPDeviceService : public IOService {
    OSDeclareDefaultStructors(AppleSEPDeviceService)
public:
    AppleSEPEndpoint *getEndpoint(OSObject *, void (*)(OSObject *, void *, void *), void *);
};
OSDefineMetaClassAndStructors(AppleSEPDeviceService, IOService)

AppleSEPEndpoint *AppleSEPDeviceService::getEndpoint(OSObject *, void (*)(OSObject *, void *, void *), void *) {return nullptr;}
