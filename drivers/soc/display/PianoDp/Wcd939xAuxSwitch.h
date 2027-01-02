// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room WCD9395 USB-SS SBU/AUX switch controller (paged 16-bit I2C protocol at 0x0e).
//
// SM8635 (muyu) hardware facts (live-fdt.dts):
//   - I2C device: wcd_usbss: wcd939x_i2c@e on qupv3_se0_i2c (0x00a80000, SPI 0x161)
//   - Supply: vdd-usb-cp = pmxr2230_l7 (1.8 V)
//   - Reset: GPIO 119
//   - SPMI: 0x00 0xb6 0x01 0x03, nvmem sdam@b600 (0x50 bytes)
//
// Paged 16-bit I2C wire protocol (WCD9395 USB-SS block, page 0x04):
//   - Register 0x00 selects the active 8-bit register page (reg16 >> 8);
//     subsequent reads/writes address (reg16 & 0xff) within that page.
//   - 0x0419 (USB_SS_CNTL) bit 4 exits standby; allow 12 ms settle before
//     switching SBU paths or reading status.
//   - 0x0403 (SWITCH_SETTINGS_ENABLE) enables device, USB2 D+/D-, and SBU paths.
//   - 0x0404 (SWITCH_SELECT0) selects normal vs flipped SBU AUX orientation.
//   - 0x0407 (SWITCH_STATUS1) readback verifies SBU switch closure:
//       (status1 & 0xcc) == 0x48 (CC1 normal), 0x84 (CC2 flipped), 0x00 (open).
//
// Zero kernel dependencies; host-testable.
#pragma once

#include "PianoDpBoard.h"
#include <stdint.h>

namespace pianodp {

enum class Wcd939xMode : uint8_t {
    Isolated  = 0, // Sleep / safe high-Z: SBU1/SBU2 disconnected
    UsbOnly   = 1, // USB2/audio safe idle, SBU AUX disconnected
    DpNormal  = 2, // CC1 normal: SBU1 -> AUX_P, SBU2 -> AUX_N
    DpFlipped = 3, // CC2 reverse: SBU1 -> AUX_N, SBU2 -> AUX_P
};

enum class Wcd939xStatus : int {
    Ok           = 0,
    InvalidArg   = -1,
    NotReady     = -2,
    SupplyError  = -3,
    ResetError   = -4,
    I2cError     = -5,
    ReadbackFail = -6,
};

// Clean-room WCD9395 USB-SS paged 16-bit register interface (I2C 7-bit addr 0x0e).
namespace wcd939x_reg {
constexpr uint8_t  kPageSelect              = 0x00u;   // 8-bit page register on every page
constexpr uint8_t  kPageUsbss               = 0x04u;   // USB-SS register page
constexpr uint8_t  kPageInvalid             = 0xffu;

constexpr uint16_t kRegSwitchSettingsEnable = 0x0403u; // SWITCH_SETTINGS_ENABLE
constexpr uint16_t kRegSwitchSelect0        = 0x0404u; // SWITCH_SELECT0
constexpr uint16_t kRegSwitchStatus1        = 0x0407u; // SWITCH_STATUS1 (readback verify)
constexpr uint16_t kRegStandbyCtrl          = 0x0419u; // USB_SS_CNTL (bit 4 exits standby)

constexpr uint8_t  kStandbyExitBit          = 1u << 4; // 0x10: wake USB-SS from standby
constexpr uint32_t kStandbySettleUs         = 12000u;  // 12 ms settle after standby exit

// 0x0403 SWITCH_SETTINGS_ENABLE bits
constexpr uint8_t  kEnDevice                = 1u << 7; // Device active
constexpr uint8_t  kEnSbuP                  = 1u << 6; // SBU AUX_P switch enable
constexpr uint8_t  kEnSbuN                  = 1u << 5; // SBU AUX_N switch enable
constexpr uint8_t  kEnSbuMask               = kEnSbuP | kEnSbuN;
constexpr uint8_t  kEnUsbDn                 = 1u << 4; // USB D- switch enable
constexpr uint8_t  kEnUsbDp                 = 1u << 3; // USB D+ switch enable
constexpr uint8_t  kEnUsbMask               = kEnUsbDn | kEnUsbDp;

// 0x0404 SWITCH_SELECT0 bits
constexpr uint8_t  kSelUsb                  = 0x18u;   // Route DN/DP to USB2
constexpr uint8_t  kSelSbuNormal            = 0x00u;   // CC1: SBU1->AUX_P, SBU2->AUX_N
constexpr uint8_t  kSelSbuFlipped           = 0x60u;   // CC2: SBU1->AUX_N, SBU2->AUX_P

// 0x0407 SWITCH_STATUS1 SBU readback verification mask & expected values
constexpr uint8_t  kStatus1SbuMask          = 0xccu;   // SBU2[7:6] | SBU1[3:2]
constexpr uint8_t  kStatus1SbuOpen          = 0x00u;   // Isolated / UsbOnly
constexpr uint8_t  kStatus1SbuNormal        = 0x48u;   // CC1: SBU2=01, SBU1=10
constexpr uint8_t  kStatus1SbuFlipped       = 0x84u;   // CC2: SBU2=10, SBU1=01
}  // namespace wcd939x_reg

struct Wcd939xPlan {
    bool    needPreIsolate  = false; // break-before-make before changing SBU orientation
    uint8_t preEnable       = 0u;    // 0x0403 pre-isolate value
    uint8_t selectVal       = 0u;    // 0x0404 value
    uint8_t enableVal       = 0u;    // 0x0403 value
    uint8_t expectedStatus1 = 0u;    // expected (0x0407 & 0xcc)
    bool    needSettleDelay = false;
};

// Abstract board I/O hooks (real kext binds QUPv3 SE0 I2C, TLMM GPIO 119, pmxr2230_l7).
struct Wcd939xIo {
    void *ctx = nullptr;
    int  (*i2cRead)(void *ctx, uint8_t addr, uint8_t reg, uint8_t *out) = nullptr;
    int  (*i2cWrite)(void *ctx, uint8_t addr, uint8_t reg, uint8_t val) = nullptr;
    int  (*setSupply)(void *ctx, bool on, uint32_t uv) = nullptr;
    int  (*setReset)(void *ctx, bool asserted) = nullptr;
    void (*delayUs)(void *ctx, uint32_t us) = nullptr;
};

// Pure break-before-make planner for WCD9395 SBU/AUX switch transitions.
inline Wcd939xPlan planWcd939x(Wcd939xMode target, uint8_t curEnable, Wcd939xMode curMode) {
    Wcd939xPlan p;
    const bool curSbuOn = (curEnable & wcd939x_reg::kEnSbuMask) != 0u;

    // Always isolate SBU first when turning SBU off or changing orientation (break-before-make).
    // When transitioning to Isolated (e.g. cold init with unknown prior silicon state), always
    // clear kEnSbuMask first if curSbuOn is set.
    if (curSbuOn && (target != curMode || target == Wcd939xMode::Isolated)) {
        p.needPreIsolate = true;
        p.preEnable = static_cast<uint8_t>(curEnable & static_cast<uint8_t>(~wcd939x_reg::kEnSbuMask));
    }

    switch (target) {
    case Wcd939xMode::Isolated:
        p.selectVal       = 0x00u;
        p.enableVal       = 0x00u;
        p.expectedStatus1 = wcd939x_reg::kStatus1SbuOpen;
        p.needSettleDelay = curSbuOn;
        break;
    case Wcd939xMode::UsbOnly:
        p.selectVal       = wcd939x_reg::kSelUsb;
        p.enableVal       = static_cast<uint8_t>(wcd939x_reg::kEnDevice | wcd939x_reg::kEnUsbMask);
        p.expectedStatus1 = wcd939x_reg::kStatus1SbuOpen;
        p.needSettleDelay = curSbuOn;
        break;
    case Wcd939xMode::DpNormal:
        p.selectVal       = static_cast<uint8_t>(wcd939x_reg::kSelUsb | wcd939x_reg::kSelSbuNormal);
        p.enableVal       = static_cast<uint8_t>(wcd939x_reg::kEnDevice | wcd939x_reg::kEnUsbMask |
                                                 wcd939x_reg::kEnSbuMask);
        p.expectedStatus1 = wcd939x_reg::kStatus1SbuNormal;
        p.needSettleDelay = true;
        break;
    case Wcd939xMode::DpFlipped:
        p.selectVal       = static_cast<uint8_t>(wcd939x_reg::kSelUsb | wcd939x_reg::kSelSbuFlipped);
        p.enableVal       = static_cast<uint8_t>(wcd939x_reg::kEnDevice | wcd939x_reg::kEnUsbMask |
                                                 wcd939x_reg::kEnSbuMask);
        p.expectedStatus1 = wcd939x_reg::kStatus1SbuFlipped;
        p.needSettleDelay = true;
        break;
    }
    return p;
}

class Wcd939xAuxSwitch {
public:
    Wcd939xAuxSwitch() = default;

    void bind(const Wcd939xIo &io) {
        io_ = io;
        curPage_ = wcd939x_reg::kPageInvalid;
    }

    bool        isProbed() const { return probed_; }
    bool        isSleeping() const { return sleeping_; }
    bool        isSupplyOn() const { return supplyOn_; }
    bool        isStandbyExited() const { return standbyExited_; }
    uint8_t     curPage() const { return curPage_; }
    uint8_t     curEnable() const { return curEnable_; }
    uint8_t     lastStatus1() const { return lastStatus1_; }
    Wcd939xMode mode() const { return mode_; }
    uint32_t    switchCount() const { return switchCount_; }
    uint32_t    errorCount() const { return errorCount_; }

    // Paged 16-bit register I/O: writes page (reg16 >> 8) to 0x00 when page changes,
    // then reads/writes the 8-bit low register (reg16 & 0xff).
    Wcd939xStatus readReg16(uint16_t reg16, uint8_t *out) {
        if (!io_.i2cRead || !io_.i2cWrite || !out) return Wcd939xStatus::InvalidArg;
        const Wcd939xStatus pRc = selectPage(static_cast<uint8_t>(reg16 >> 8));
        if (pRc != Wcd939xStatus::Ok) return pRc;
        if (io_.i2cRead(io_.ctx, board::kWcdUsbssI2cAddr,
                        static_cast<uint8_t>(reg16 & 0xffu), out) != 0) {
            curPage_ = wcd939x_reg::kPageInvalid;
            return Wcd939xStatus::I2cError;
        }
        return Wcd939xStatus::Ok;
    }

    Wcd939xStatus writeReg16(uint16_t reg16, uint8_t val) {
        if (!io_.i2cWrite) return Wcd939xStatus::InvalidArg;
        const Wcd939xStatus pRc = selectPage(static_cast<uint8_t>(reg16 >> 8));
        if (pRc != Wcd939xStatus::Ok) return pRc;
        if (io_.i2cWrite(io_.ctx, board::kWcdUsbssI2cAddr,
                         static_cast<uint8_t>(reg16 & 0xffu), val) != 0) {
            curPage_ = wcd939x_reg::kPageInvalid;
            return Wcd939xStatus::I2cError;
        }
        return Wcd939xStatus::Ok;
    }

    // Powers pmxr2230_l7 (1.8 V), pulses GPIO 119 reset cleanly, selects page 0x04 via reg 0x00,
    // exits standby via 0x0419 bit 4 + 12 ms settle, and leaves the switch in safe Isolated state.
    Wcd939xStatus init() {
        if (!io_.i2cRead || !io_.i2cWrite) return Wcd939xStatus::InvalidArg;
        curPage_ = wcd939x_reg::kPageInvalid;
        standbyExited_ = false;
        if (io_.setSupply && !supplyOn_) {
            if (io_.setSupply(io_.ctx, true, board::kWcdUsbssSupplyUv) != 0) {
                ++errorCount_;
                return Wcd939xStatus::SupplyError;
            }
            supplyOn_ = true;
        }
        if (io_.setReset) {
            if (io_.setReset(io_.ctx, true) != 0) {
                ++errorCount_;
                return Wcd939xStatus::ResetError;
            }
            delay(500u);
            if (io_.setReset(io_.ctx, false) != 0) {
                ++errorCount_;
                return Wcd939xStatus::ResetError;
            }
            delay(1000u);
        }

        // Write page 0x04 to 0x00, read 0x0419, set bit 4 to exit standby, and settle 12 ms.
        uint8_t cntl = 0u;
        if (readReg16(wcd939x_reg::kRegStandbyCtrl, &cntl) != Wcd939xStatus::Ok ||
            writeReg16(wcd939x_reg::kRegStandbyCtrl,
                       static_cast<uint8_t>(cntl | wcd939x_reg::kStandbyExitBit)) != Wcd939xStatus::Ok) {
            ++errorCount_;
            probed_ = false;
            return Wcd939xStatus::I2cError;
        }
        delay(wcd939x_reg::kStandbySettleUs);
        standbyExited_ = true;
        probed_ = true;
        sleeping_ = false;

        uint8_t en = 0u;
        if (readReg16(wcd939x_reg::kRegSwitchSettingsEnable, &en) == Wcd939xStatus::Ok) {
            curEnable_ = en;
        } else {
            curEnable_ = 0u;
        }
        return setMode(Wcd939xMode::Isolated);
    }

    // Convenience helper for AltMode DP orientation switching.
    Wcd939xStatus configureDp(bool dpActive, bool flipped) {
        if (!dpActive) return setMode(Wcd939xMode::UsbOnly);
        return setMode(flipped ? Wcd939xMode::DpFlipped : Wcd939xMode::DpNormal);
    }

    Wcd939xStatus setMode(Wcd939xMode target) {
        if (!probed_ || !io_.i2cWrite || !io_.i2cRead) return Wcd939xStatus::NotReady;
        if (sleeping_ && target != Wcd939xMode::Isolated) return Wcd939xStatus::NotReady;

        const Wcd939xPlan plan = planWcd939x(target, curEnable_, mode_);

        if (plan.needPreIsolate) {
            if (writeReg16(wcd939x_reg::kRegSwitchSettingsEnable, plan.preEnable) != Wcd939xStatus::Ok) {
                ++errorCount_;
                failClosed();
                return Wcd939xStatus::I2cError;
            }
            curEnable_ = plan.preEnable;
            delay(40u);
        }

        if (writeReg16(wcd939x_reg::kRegSwitchSelect0, plan.selectVal) != Wcd939xStatus::Ok ||
            writeReg16(wcd939x_reg::kRegSwitchSettingsEnable, plan.enableVal) != Wcd939xStatus::Ok) {
            ++errorCount_;
            failClosed();
            return Wcd939xStatus::I2cError;
        }

        if (plan.needSettleDelay) delay(20u);

        // Readback verify 0x0407 (SWITCH_STATUS1): (val & 0xcc) == 0x48 (normal) / 0x84 (flipped) / 0x00 (open).
        uint8_t status1 = 0u;
        if (readReg16(wcd939x_reg::kRegSwitchStatus1, &status1) != Wcd939xStatus::Ok) {
            ++errorCount_;
            failClosed();
            return Wcd939xStatus::I2cError;
        }
        lastStatus1_ = status1;
        if ((status1 & wcd939x_reg::kStatus1SbuMask) != plan.expectedStatus1) {
            ++errorCount_;
            failClosed();
            return Wcd939xStatus::ReadbackFail;
        }

        curEnable_ = plan.enableVal;
        mode_ = target;
        ++switchCount_;
        return Wcd939xStatus::Ok;
    }

    // Release a failed probe without marking the system as asleep.
    Wcd939xStatus release() { return isolateAndPowerDown(false); }
    Wcd939xStatus sleepIsolate() { return isolateAndPowerDown(true); }

    // System wake: re-power supply, release reset, re-select page, exit standby + 12 ms settle.
    Wcd939xStatus wakeResume() {
        sleeping_ = false;
        return init();
    }

private:
    // Break SBU/AUX, re-enter standby, assert reset and drop the 1.8 V vote.
    Wcd939xStatus isolateAndPowerDown(bool sleeping) {
        Wcd939xStatus rc = Wcd939xStatus::Ok;
        if (probed_ && io_.i2cWrite && io_.i2cRead) {
            rc = setMode(Wcd939xMode::Isolated);
            uint8_t cntl = 0u;
            if (readReg16(wcd939x_reg::kRegStandbyCtrl, &cntl) == Wcd939xStatus::Ok) {
                (void)writeReg16(wcd939x_reg::kRegStandbyCtrl,
                                 static_cast<uint8_t>(cntl & static_cast<uint8_t>(~wcd939x_reg::kStandbyExitBit)));
            }
        } else {
            mode_ = Wcd939xMode::Isolated;
            curEnable_ = 0u;
        }
        sleeping_ = sleeping;
        standbyExited_ = false;
        if (io_.setReset) {
            if (io_.setReset(io_.ctx, true) != 0 && rc == Wcd939xStatus::Ok) {
                ++errorCount_;
                rc = Wcd939xStatus::ResetError;
            }
        }
        if (io_.setSupply && supplyOn_) {
            if (io_.setSupply(io_.ctx, false, 0u) != 0) {
                ++errorCount_;
                if (rc == Wcd939xStatus::Ok) rc = Wcd939xStatus::SupplyError;
            } else {
                supplyOn_ = false;
            }
        }
        probed_ = false;
        curPage_ = wcd939x_reg::kPageInvalid;
        return rc;
    }

    Wcd939xStatus selectPage(uint8_t page) {
        if (curPage_ == page) return Wcd939xStatus::Ok;
        if (io_.i2cWrite(io_.ctx, board::kWcdUsbssI2cAddr, wcd939x_reg::kPageSelect, page) != 0) {
            curPage_ = wcd939x_reg::kPageInvalid;
            return Wcd939xStatus::I2cError;
        }
        curPage_ = page;
        return Wcd939xStatus::Ok;
    }

    void delay(uint32_t us) const {
        if (io_.delayUs && us) io_.delayUs(io_.ctx, us);
    }

    void failClosed() {
        // Best-effort safe isolation without recursing.
        if (io_.i2cWrite) {
            (void)writeReg16(wcd939x_reg::kRegSwitchSettingsEnable, 0u);
            (void)writeReg16(wcd939x_reg::kRegSwitchSelect0, 0u);
        }
        curEnable_ = 0u;
        mode_ = Wcd939xMode::Isolated;
    }

    Wcd939xIo   io_{};
    bool        probed_        = false;
    bool        sleeping_      = false;
    bool        supplyOn_      = false;
    bool        standbyExited_ = false;
    uint8_t     curPage_       = wcd939x_reg::kPageInvalid;
    uint8_t     curEnable_     = 0u;
    uint8_t     lastStatus1_   = 0u;
    Wcd939xMode mode_          = Wcd939xMode::Isolated;
    uint32_t    switchCount_   = 0u;
    uint32_t    errorCount_    = 0u;
};

}  // namespace pianodp
