// SPDX-License-Identifier: BSD-2-Clause-Patent
// Integer DPI for IOMFB's dot-pitch contract. One inch is exactly 25.4 mm.
#pragma once
#include <stdint.h>

namespace gopdisplay {

inline uint32_t dotsPerInch(uint32_t pixelsWide, uint32_t widthMM)
{
    if (!widthMM)
        return 0;
    return static_cast<uint32_t>((uint64_t(pixelsWide) * 254 + uint64_t(widthMM) * 5) /
                                 (uint64_t(widthMM) * 10));
}

} // namespace gopdisplay
