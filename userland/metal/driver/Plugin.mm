// SPDX-License-Identifier: BSD-2-Clause-Patent
// The class the system finds by the accelerator's MetalPluginClassName. IOGPU.framework loads this bundle, makes one for each
// accelerator and gives Metal the device its initializer returns.
#ifdef TURNIP_METAL_PLUGIN_HOST_TEST
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#else
#import "Device.h"
#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#endif

namespace turnip_plugin_policy {

// Exact whitespace-delimited token check in boot-args strings (rejects prefix/suffix substrings).
inline bool bootArgContainsToken(const char *bootargs, const char *needle) {
    if (!bootargs || !needle || needle[0] == '\0') return false;
    const size_t nlen = strlen(needle);
    const char *p = bootargs;
    while ((p = strstr(p, needle)) != nullptr) {
        const bool leftOk = (p == bootargs) || p[-1] == ' ' || p[-1] == '\t';
        const bool rightOk = p[nlen] == '\0' || p[nlen] == ' ' || p[nlen] == '\t';
        if (leftOk && rightOk) return true;
        p += nlen;
    }
    return false;
}

inline bool shouldEnableCaTripleBuffer(bool isWindowServer, const char *envTripleBuffer,
                                       const char *bootargs, const char *pianoBootargs) {
    if (!isWindowServer) return false;
    if (envTripleBuffer && envTripleBuffer[0] == '0' && envTripleBuffer[1] == '\0') return false;
    return bootArgContainsToken(bootargs, "ca-triple-buffer=1") ||
           bootArgContainsToken(pianoBootargs, "ca-triple-buffer=1");
}

}  // namespace turnip_plugin_policy

#ifndef TURNIP_METAL_PLUGIN_HOST_TEST

__attribute__((visibility("default")))
@interface TurnipMetalDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(io_service_t)port;
@end

namespace {

bool isWindowServerProcess() {
    const char *prog = getprogname();
    return prog && strcmp(prog, "WindowServer") == 0;
}

void configureCaTripleBuffer() {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (!isWindowServerProcess()) return;
        char bootargs[2048] = {};
        size_t sz = sizeof(bootargs) - 1;
        if (sysctlbyname("kern.bootargs", bootargs, &sz, nullptr, 0) != 0) bootargs[0] = '\0';
        char pianoBootargs[2048] = {};
        size_t psz = sizeof(pianoBootargs) - 1;
        if (sysctlbyname("kern.piano_bootargs", pianoBootargs, &psz, nullptr, 0) != 0) pianoBootargs[0] = '\0';
        if (!turnip_plugin_policy::shouldEnableCaTripleBuffer(
                true, getenv("TURNIP_METAL_CA_TRIPLE_BUFFER"), bootargs, pianoBootargs)) {
            return;
        }
        auto setOption = reinterpret_cast<void (*)(unsigned, bool)>(dlsym(RTLD_DEFAULT, "CASetDebugOption"));
        auto optionName = reinterpret_cast<const char *(*)(unsigned)>(dlsym(RTLD_DEFAULT, "CAGetDebugOptionEnvVariableName"));
        unsigned index = ~0u;
        for (unsigned i = 0; optionName && i < 1024; ++i) {
            const char *name = optionName(i);
            if (!name) break;
            if (strcmp(name, "CA_FORCE_TRIPLE_BUFFERED_LATENCY") == 0) {
                index = i;
                break;
            }
        }
        const bool didSet = setOption && index != ~0u;
        if (didSet) setOption(index, true);
        os_log(OS_LOG_DEFAULT, "Adreno Metal: CA_FORCE_TRIPLE_BUFFERED_LATENCY %{public}s (option %u)",
               didSet ? "set" : "not found", index);
    });
}

__attribute__((constructor)) void initCaTripleBufferOnLoad() { configureCaTripleBuffer(); }

// Core Animation asks its settings and not the device whether to compress the surfaces it makes. The display reads the compositor's
// compressed; an application's stay in plain rows, which the CPU reads as well, unless TURNIP_METAL_APP_UBWC=1 is explicitly set.
// Use an in-memory volatile NSArgumentDomain override when plain rows are wanted (so cfprefsd / disk plists are never poisoned across
// runs), and actively clear any legacy persisted keys when TURNIP_METAL_APP_UBWC=1 is requested.
void keepApplicationSurfacesPlain() {
    if (isWindowServerProcess()) return;
    const char *appUbwc = getenv("TURNIP_METAL_APP_UBWC");
    if (appUbwc && appUbwc[0] == '1' && appUbwc[1] == '\0') {
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), nullptr, kCFPreferencesCurrentApplication);
        CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), nullptr, kCFPreferencesCurrentApplication);
        CFPreferencesSetValue(CFSTR("CAEnableFramebufferCompression"), nullptr, kCFPreferencesCurrentApplication,
                              kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
        CFPreferencesSetValue(CFSTR("CAEnableIOSurfaceCompression"), nullptr, kCFPreferencesCurrentApplication,
                              kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
        CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
        return;
    }
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSMutableDictionary<NSString *, id> *args = [[defaults volatileDomainForName:NSArgumentDomain] mutableCopy];
    if (!args) args = [NSMutableDictionary dictionary];
    args[@"CAEnableFramebufferCompression"] = @NO;
    args[@"CAEnableIOSurfaceCompression"] = @NO;
    [defaults setVolatileDomain:args forName:NSArgumentDomain];
}

}  // namespace

@implementation TurnipMetalDevice

- (id)initWithAcceleratorPort:(io_service_t)port {
    static AdrenoDevice *device;
    static NSMutableArray *shells = [NSMutableArray array];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        configureCaTripleBuffer();
        keepApplicationSurfacesPlain();
        device = [[AdrenoDevice alloc] initWithAccelerator:port];
        if (!device) os_log_error(OS_LOG_DEFAULT, "Adreno Metal: no device in %{public}s", getprogname());
    });
    // The superclass has no user client to open, and its dealloc would close one, so this object is never let go.
    @synchronized(shells) { [shells addObject:self]; }
    return (id)device;
}

@end
#endif
