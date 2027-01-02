// SPDX-License-Identifier: BSD-2-Clause-Patent
// MobileGestalt reads the Wi-Fi module's maker from the "vendor-id" of Apple's Broadcom driver class and waits five seconds for
// one to appear. BlueTool asks for it each time Bluetooth starts, and bluetoothd waits for BlueTool. The name comes from the
// personality.
#include <IOKit/IOService.h>

class AppleOLYHAL : public IOService {
    OSDeclareDefaultStructors(AppleOLYHAL)
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) return false;
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(AppleOLYHAL, IOService)
