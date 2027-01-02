// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline companion to check-muyu-camera-module.py. No device access.
#include "../../drivers/soc/camera/MuyuCameraProbe.h"
#include "../../drivers/soc/camera/MuyuCameraRing.h"
#include <cstdio>

using namespace muyu_cam;

template <size_t N>
static void sequence(const char *name, const RearStep (&steps)[N])
{
    std::printf("\"%s\":[", name);
    for (size_t i = 0; i < N; ++i) {
        const auto &s = steps[i];
        const auto *rail = rearSupply(s.action);
        std::printf("%s[%u,%u,%u,\"%s\"]", i ? "," : "", unsigned(s.action),
                    s.value, s.delayMs, rail ? rail->supplyName : "");
    }
    std::printf("],");
}

int main()
{
    const auto &t = *cciTiming(kRearCciSourceHz == 37500000, kRearProbeBusMode);
    std::printf("{\"rear\":[\"%s\",%u,%u,%u],\"front\":[\"%s\",%u,%u,%u],",
                kRearModuleName, kRearSensorI2cAddr7, kRearChipIdReg, kRearExpectedChipId,
                kFrontModuleName, kFrontSensorI2cAddr7, kFrontChipIdReg, kFrontExpectedChipId);
    std::printf("\"cci\":[%u,%u,%u,%u,%u],\"timing\":[%u,%u,%u,%u,%u,%u,%u,%u,%u],",
                kRearCciSourceHz, kRearCciSourceClk, kRearCciBranchClk, kRearCciM1SdaGpio, kRearCciM1SclGpio,
                t.thigh, t.tlow, t.tsuSto, t.tsuSta, t.thdDat, t.thdSta, t.tbuf, t.trdhld, t.tsp);
    sequence("up", kRearProbeUp);
    sequence("down", kRearProbeDown);
    std::printf("\"slot_bytes\":%u,\"geometry\":[", kMuyuCameraSlotBytes);
    // Use the synthetic bench's 64-byte row alignment. This checks
    // capacity only, not physical allocation, Bayer order or CSI routing.
    unsigned w, h, i = 0;
    while (std::scanf("%u %u", &w, &h) == 2) {
        if (w < 8 || w > 16384 || w % 4 || h < 8 || h > 16384 || h % 2) return 1;
        MuyuCameraLiveFrame frame{};
        frame.version = kMuyuCameraLiveVersion;
        frame.sensor = kMuyuCameraRear;
        frame.width = w;
        frame.height = h;
        frame.stride = (w / 4 * 5 + 63) & ~63u;
        frame.bytes = frame.stride * h;
        const bool fits = validateLiveFrameGeometry(frame, kMuyuCameraRear, kMuyuCameraSlotBytes);
        std::printf("%s[%u,%u,%u,%u,%s]", i++ ? "," : "", w, h, frame.stride, frame.bytes,
                    fits ? "true" : "false");
    }
    std::puts("]}");
}
