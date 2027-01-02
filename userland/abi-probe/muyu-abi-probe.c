// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only service hierarchy check. IOKit does not expose measured vtable lengths.
#include "AbiProbeCore.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>

static int run_iokit_checks(void)
{
    static const MuyuAbiVtableSpec kSpecs[] = {
        { "AGXAccelerator",   "IOAccelerator",        272u, 256u },
        { "MuyuGpu",          "IOService",            128u,  64u },
        { "PianoWifi80211",   "IOEthernetController", 256u, 128u },
        { "MuyuCamera",       "IOService",            128u,  64u },
        { "Sm8750Bluetooth",  "IOService",            128u,  64u },
        { "NativeGopDisplay", "IOService",            128u,  64u },
    };
    unsigned present = 0;
    unsigned mismatches = 0;

    for (size_t i = 0; i < sizeof(kSpecs) / sizeof(kSpecs[0]); ++i) {
        const MuyuAbiVtableSpec *s = &kSpecs[i];
        io_service_t svc = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(s->serviceClass));
        if (!svc) {
            printf("IOKIT-ABI service=%s state=absent expected_super=%s reference_slot_limit=%u\n",
                   s->serviceClass, s->expectedSuperclass, s->vtableSlots);
            continue;
        }
        ++present;
        char chainBuf[16][128];
        const char *chainPtrs[16];
        size_t depth = 0;
        CFStringRef cur = IOObjectCopyClass(svc);
        while (cur && depth < 16) {
            if (!CFStringGetCString(cur, chainBuf[depth], sizeof(chainBuf[depth]), kCFStringEncodingUTF8)) {
                break;
            }
            chainPtrs[depth] = chainBuf[depth];
            ++depth;
            CFStringRef next = IOObjectCopySuperclassForClass(cur);
            CFRelease(cur);
            cur = next;
        }
        if (cur)
            CFRelease(cur);
        const bool ok = muyu_abi_chain_inherits(chainPtrs, depth, s->expectedSuperclass);
        if (!ok)
            ++mismatches;
        printf("IOKIT-ABI service=%s state=present inherits_%s=%d depth=%zu reference_slot_limit=%u\n",
               s->serviceClass, s->expectedSuperclass, ok ? 1 : 0, depth, s->vtableSlots);
        IOObjectRelease(svc);
    }
    printf("IOKIT-ABI summary present=%u/%zu mismatches=%u vtable=not-measured\n",
           present, sizeof(kSpecs) / sizeof(kSpecs[0]), mismatches);
    return muyu_abi_result(present, mismatches);
}

int main(int argc, char **argv)
{
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "--iokit") == 0))
        return run_iokit_checks();
    fprintf(stderr, "usage: muyu-abi-probe [--iokit]\n");
    return 2;
}
