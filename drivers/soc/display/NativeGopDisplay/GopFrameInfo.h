// SPDX-License-Identifier: BSD-2-Clause-Patent
// FrameInfo keys NativeGopDisplay advertises through supported_frame_info (slot 320): the five SwapInfo words sent by
// do_swap_info_notify_gated, in order, with *mask=0 for classic OSAsyncReference64 transport.
// Portable (no kernel headers): NativeGopDisplay.cpp is the kernel side, tests/gop_host.cpp the host test.
#pragma once
#include <string.h>

namespace gopframeinfo {

enum : unsigned { kKeyCount = 5, kKeySize = 64 };

// Writes count, mask and the 64-byte key buffer before checking index, as the legacy OSAsyncReference64 contract
// expects; returns false when index is out of range.
inline bool supported(unsigned index, unsigned *count, char (*key)[64], unsigned *mask)
{
    static const char *const kKeys[kKeyCount] = {
        "Presentation_time",
        "Presentation_delta",
        "Requested_presentation",
        "Flags",
        "CA_mode",
    };
    *count = kKeyCount;
    *mask = 0;
    memset(*key, 0, kKeySize);
    if (index >= kKeyCount)
        return false;
    const char *name = kKeys[index];
    unsigned n = 0;
    while (n + 1 < kKeySize && name[n]) {
        (*key)[n] = name[n];
        ++n;
    }
    (*key)[n] = '\0';
    return true;
}

} // namespace gopframeinfo
