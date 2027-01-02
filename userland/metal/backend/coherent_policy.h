// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <cstdlib>
#include <cstring>

namespace adreno {

// Full 3.2 MiB LLCC SCID 9 WB-IS coherency policy (CPU VM_WIMG_DEFAULT + GPU MAIR[1]=0xff SH=3).
// Defaults ON whenever the kernel advertises cached coherent memory (GpuInfoCached);
// set TURNIP_METAL_COHERENT_INTERNAL=0 to fall back to uncached/WC (Storage::Shared) paths.
inline bool coherentInternalEnabled(bool cachedMemory, const char *envValue) {
    if (!cachedMemory)
        return false;
    return !(envValue && std::strcmp(envValue, "0") == 0);
}

inline bool coherentInternalEnabled(bool cachedMemory) {
    static const bool disabled = [] {
        const char *env = std::getenv("TURNIP_METAL_COHERENT_INTERNAL");
        return env && std::strcmp(env, "0") == 0;
    }();
    return cachedMemory && !disabled;
}

}  // namespace adreno
