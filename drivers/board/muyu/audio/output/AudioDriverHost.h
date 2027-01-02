// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOAudio2Device::newUserClient's test in macOS 27.3; a user client reads the Mic before coreaudiod applies the TCC grant.
// Platform code too: under the development boot policy a com.apple.private entitlement alone does not prove
// an Apple binary. coreaudiod and Core-Audio-Driver-Service hold the entitlement and are in the system trust cache.
#pragma once

#define PIANO_AUDIO_DRIVER_HOST_ENTITLEMENT "com.apple.private.audio.driver-host"

struct AudioDriverHost {
    bool entitled, platform;
    bool allowed() const { return entitled && platform; }
};

#ifdef KERNEL
#include <IOKit/IOUserClient.h>
#include <kern/task.h>

inline AudioDriverHost audioDriverHost(task_t task) {
    OSObject *value = IOUserClient::copyClientEntitlement(task, PIANO_AUDIO_DRIVER_HOST_ENTITLEMENT);
    const bool entitled = value && value != kOSBooleanFalse;
    if (value) value->release();
    return {entitled, task_get_platform_binary(task) != 0};
}
#endif
