// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOLib.h>

namespace pianoaudio {
// Separate kexts cannot share a header-static IOLock. Claim one registry token
// under the recursive property gate, releasing the gate before touching GPIO.
// Serialize the board's bit-bang transfers conservatively (amps currently on
// 44/45, primary KTZ on 52/53). Only call from a sleepable thread.
class SharedI2cLock {
    static constexpr const char *key() { return "muyu-gpio-i2c-busy"; }
    static IOReturn claim(OSObject *target, void *, void *, void *, void *)
    {
        auto *root = static_cast<IORegistryEntry *>(target);
        if (root->getProperty(key())) return kIOReturnBusy;
        return root->setProperty(key(), true) ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IORegistryEntry *owner = nullptr;
public:
    SharedI2cLock()
    {
        auto *root = IORegistryEntry::getRegistryRoot();
        for (unsigned i = 0; root && i < 25; ++i) {
            const IOReturn rc = root->runPropertyAction(claim, root);
            if (rc == kIOReturnSuccess) owner = root;
            if (rc != kIOReturnBusy) break;
            IOSleep(1);
        }
    }
    SharedI2cLock(const SharedI2cLock &) = delete;
    SharedI2cLock &operator=(const SharedI2cLock &) = delete;
    ~SharedI2cLock() { if (owner) owner->removeProperty(key()); }
    explicit operator bool() const { return owner != nullptr; }
};
}
