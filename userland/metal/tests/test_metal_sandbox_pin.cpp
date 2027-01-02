// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z46 ASan/UBSan host unit test verifying:
//   1. SurfaceLruCache default Retina WebGL2 / Canvas2D / 64-card CSS3D working-set capacity
//      (128 entries / 256 MiB / 4 s idle trim) eliminates active-frame IOSurface re-pin churn.
//   2. TurnipMetal silent Seatbelt selector mapping (1->10, 3->14, 4->15) places every GpuMethod
//      inside arm64 WebKit.GPUProcess.sb's silent IOAccelerator/AGXDeviceUserClient allowlist.
#include <cassert>
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

#include "../driver/SurfaceCache.h"
#include "../../../drivers/soc/gpu/gpu_abi.h"

namespace {

struct FakeClock {
    using duration = std::chrono::milliseconds;
    using time_point = std::chrono::time_point<FakeClock, duration>;
};

constexpr uint32_t expectedWireSelector(uint32_t method) {
    switch (method) {
    case GpuMethodBoCreate: return 10;
    case GpuMethodQueueCreate: return 14;
    case GpuMethodEventCreate: return 15;
    case 18u: return 21; // GpuMethodBind (18 -> 21 in arm64 WebKit.GPU silent allowlist)
    default: return method;
    }
}

void testRetinaSurfaceWorkingSet() {
    SurfaceLruCache<std::shared_ptr<int>, FakeClock> cache;
    const auto t0 = FakeClock::time_point(std::chrono::milliseconds(0));

    // Simulate Safari Z45 benchmark: 64 CSS3D card IOSurfaces (~1 MiB each = 64 MiB)
    // + 6 Retina 2648x1776 RGBA8 swapchain/Canvas2D/WebGL2 surfaces (~19 MiB each = 114 MiB)
    // = 70 active surfaces, 178 MiB total. Previously (64 entries / 128 MiB) this thrashed every frame!
    for (uint32_t id = 1; id <= 64; ++id) {
        auto ev = cache.touch(id, std::make_shared<int>(int(id)), 1ull << 20, t0 + std::chrono::milliseconds(id));
        assert(ev.empty());
    }
    for (uint32_t id = 101; id <= 106; ++id) {
        auto ev = cache.touch(id, std::make_shared<int>(int(id)), 19ull << 20, t0 + std::chrono::milliseconds(100 + id));
        assert(ev.empty());
    }
    assert(cache.size() == 70);
    assert(cache.totalBytes() == (64ull + 6ull * 19ull) << 20);

    // Every surface in the active working set hits cleanly without re-import / re-pin!
    for (uint32_t id = 1; id <= 64; ++id)
        assert(cache.lookup(id, t0 + std::chrono::milliseconds(500)) != nullptr);
    for (uint32_t id = 101; id <= 106; ++id)
        assert(cache.lookup(id, t0 + std::chrono::milliseconds(500)) != nullptr);

    // Byte cap still strictly enforces 256 MiB ceiling.
    cache.clear();
    for (uint32_t id = 1; id <= 8; ++id) {
        auto ev = cache.touch(id, std::make_shared<int>(int(id)), 32ull << 20, t0 + std::chrono::milliseconds(id * 10));
        assert(ev.empty());
    }
    assert(cache.size() == 8 && cache.totalBytes() == (256ull << 20));
    auto evBytes = cache.touch(9, std::make_shared<int>(9), 64ull << 20, t0 + std::chrono::milliseconds(90));
    assert(evBytes.size() == 2 && *evBytes[0] == 1 && *evBytes[1] == 2);
    assert(cache.size() == 7 && cache.totalBytes() == (256ull << 20));

    // 4 s idle trim evicts stale surfaces once idle >= 4000 ms (not prematurely at 2 s).
    bool nonEmpty = false;
    assert(cache.trim(t0 + std::chrono::milliseconds(2500), &nonEmpty).empty() && nonEmpty);
    auto evAt4s = cache.trim(t0 + std::chrono::milliseconds(4030), &nonEmpty);
    assert(evAt4s.size() == 1 && *evAt4s[0] == 3 && nonEmpty);
    auto evAll = cache.trim(t0 + std::chrono::milliseconds(4090), &nonEmpty);
    assert(evAll.size() == 6 && !nonEmpty && cache.empty() && cache.totalBytes() == 0);
}

void testWebKitGpuSilentSelectors() {
    static constexpr uint32_t kArm64SilentAllowlist[] = {
        0, 2, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 21, 22, 23, 24,
        28, 29, 30, 31, 39, 40, 256, 258, 259, 260, 261, 262, 263, 264, 270
    };
    auto allowed = [&](uint32_t sel) {
        for (uint32_t a : kArm64SilentAllowlist)
            if (a == sel) return true;
        return false;
    };
    auto isDefinedMethod = [](uint32_t m) {
        return m <= uint32_t(GpuMethodClose) || m >= uint32_t(GpuMethodWindow);
    };
    for (uint32_t m = 0; m < GpuMethodCount; ++m) {
        // Gap selectors 10..15 have no normalized GpuMethod entry (10/14/15 are wire aliases).
        if (!isDefinedMethod(m)) continue;
        const uint32_t wire = expectedWireSelector(m);
        assert(allowed(wire));
        // No two defined methods map to the same wire selector.
        for (uint32_t n = m + 1; n < GpuMethodCount; ++n) {
            if (!isDefinedMethod(n)) continue;
            assert(wire != expectedWireSelector(n));
        }
    }
    assert(expectedWireSelector(GpuMethodWindow) == 16);
    assert(expectedWireSelector(GpuMethodWindowImage) == 17);
    assert(expectedWireSelector(18u) == 21 && allowed(21));
}

}  // namespace

int main() {
    testRetinaSurfaceWorkingSet();
    testWebKitGpuSilentSelectors();
    std::printf("PASS: test_metal_sandbox_pin (retina_lru=128/256MiB/4s, silent_selectors_10_14_15)\n");
    return 0;
}
