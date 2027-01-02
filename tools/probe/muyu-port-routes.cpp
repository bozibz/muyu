// SPDX-License-Identifier: BSD-2-Clause-Patent
// Print only board constants. This host program does no device I/O.
#include "../../drivers/soc/camera/MuyuCameraBoard.h"
#include "../../drivers/soc/display/PianoDp/PianoDpBoard.h"
#include <cstdio>
#include <initializer_list>

int main() {
    using namespace muyu_cam;
    namespace dp = pianodp::board;
    std::printf("camcc %llu %u\n", (unsigned long long)kCamCcPa, kCamCcSize);
    for (unsigned i : {0u, 1u}) {
        const auto &s = *boardRoute(i);
        std::printf("sensor %u %llu %u %u %u %u %llu %u %u %u %u %u %u %d %d %d\n",
                    i,(unsigned long long)s.busPa,s.busSpi,s.cciMaster,s.i2cAddr7,s.csiphyId,
                    (unsigned long long)s.csiphyPa,s.csiphySize,s.csiphySpi,s.mclkGpio,s.mclkHz,
                    s.mclkCamccClkId,s.resetGpio,s.yawDeg,s.rollDeg,s.aonCameraId);
        const auto *rails = i ? kFrontSupplySpecs : kRearSupplySpecs;
        for (size_t j=0; j<(i ? kFrontSupplySpecCount : kRearSupplySpecCount); ++j) {
            auto &r=rails[j];
            std::printf("rail %u %s %s %s %u %u %u\n",i,r.supplyName,r.regulatorName,r.cmdDbName,r.minUv,r.maxUv,r.loadUa);
        }
    }
    std::printf("identity 0 %s %u\nidentity 1 %s %u\n",
                kRearModuleName,kRearExpectedChipId,kFrontModuleName,kFrontExpectedChipId);
    std::printf("switch %llu %u %u %u %s\n",(unsigned long long)dp::kQupv3Se0I2cBase,dp::kQupv3Se0I2cSpi,
                dp::kWcdUsbssI2cAddr,dp::kWcdUsbssResetGpio,dp::kWcdUsbssSupply);
    std::printf("dp %u %u\n",dp::kDpMaxPclkKhz,dp::kDpMaxLclkKhz);
    auto region=[](const char *name,uint64_t pa,uint32_t bytes) {
        std::printf("range %s %llu %u\n",name,(unsigned long long)pa,bytes);
    };
    region("dp_ahb",dp::kDpAhbBase,dp::kDpAhbSize);
    region("dp_aux",dp::kDpAuxBase,dp::kDpAuxSize);
    region("dp_link",dp::kDpLinkBase,dp::kDpLinkSize);
    region("dp_p0",dp::kDpP0Base,dp::kDpP0Size);
    region("dp_p1",dp::kDpP1Base,dp::kDpP1Size);
}
