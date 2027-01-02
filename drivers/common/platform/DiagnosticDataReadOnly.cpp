// SPDX-License-Identifier: BSD-2-Clause-Patent
// MobileGestalt in 26C5035r waits for this IOService class when it cannot
// read SysCfg. Its match callback reads AppleDiagnosticDataSysCfg and
// completes even when the client's sandbox denies that property.
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>

class AppleDiagnosticDataAccessReadOnly : public IOService {
    OSDeclareDefaultStructors(AppleDiagnosticDataAccessReadOnly)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleDiagnosticDataAccessReadOnly, IOService)

bool AppleDiagnosticDataAccessReadOnly::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    // Our provider is the /chosen nub. Publish only the board's SysCfg,
    // before notifying clients. There is no flash device or user client.
    OSObject *source = provider->copyProperty("syscfg-v2-data");
    OSData *data = OSDynamicCast(OSData, source);
    bool published = data && setProperty("AppleDiagnosticDataSysCfg", data);
    OSSafeReleaseNULL(source);
    if (!published)
        return false;

    registerService();
    return true;
}
