// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 / SM8635 (muyu) shared USB register definitions. Board-specific survey data comes from the board manifest.
// The shared USB facts (GCC clocks, QSCRATCH, SPMI windows) are PianoDwc3's (package/PianoDwc3/PianoUsbHw.h, included).
#pragma once
#include <stdint.h>
#include "PianoUsbHw.h"
#include "MuyuUsbHostBoard.h"

namespace pianousbhost {

// ------------------------------------------------------------------------------------------------------ DWC3 core (DT, LNX)
// usb@a600000: the xHCI registers are the first 32 KiB (DWC3_XHCI_REGS_END 0x7fff), the global registers start at +0xc100.
constexpr uint64_t kXhci = pianohw::kDwc3;
constexpr uint32_t kXhciBytes = 0x8000;
constexpr uint32_t kGctlPrtcapShift = 12, kGctlPrtcapMask = 3u << 12;   // GCTL[13:12]: 1 host, 2 device, 3 OTG (DRD)
enum Prtcap : uint32_t { kPrtcapNone = 0, kPrtcapHost = 1, kPrtcapDevice = 2, kPrtcapOtg = 3 };
constexpr uint32_t kGctlCoreSoftReset = 1u << 11, kGctlDsblClkGtng = 1u << 0;
constexpr uint32_t kGstsCurmodMask = 3u;                                // GSTS[1:0]: 0 device, 1 host
constexpr uint32_t kGusb2PhySusphy = 1u << 6, kGusb2PhyEnblslpm = 1u << 8;
constexpr uint32_t kGusb3PipeSusphy = 1u << 17, kGusb3PipeUxExitPx = 1u << 27, kGusb3PipeDisRxDetInP3 = 1u << 28;

// ------------------------------------------------------------------------------------------------------------- xHCI (XHCI)
constexpr uint32_t kCapLength = 0x00, kHcsParams1 = 0x04, kHcsParams2 = 0x08, kHcsParams3 = 0x0c, kHccParams1 = 0x10, kDbOff = 0x14,
                   kRtsOff = 0x18, kHccParams2 = 0x1c;
// Operational registers (from CAPLENGTH)
constexpr uint32_t kOpUsbCmd = 0x00, kOpUsbSts = 0x04, kOpPageSize = 0x08, kOpConfig = 0x38, kOpPortBase = 0x400, kOpPortStride = 0x10;
constexpr uint32_t kUsbCmdRun = 1u << 0, kUsbStsHalted = 1u << 0, kUsbStsCnr = 1u << 11, kUsbStsHce = 1u << 12;
// PORTSC
constexpr uint32_t kPortCcs = 1u << 0, kPortPed = 1u << 1, kPortOca = 1u << 3, kPortPr = 1u << 4, kPortPp = 1u << 9;
constexpr uint32_t portLinkState(uint32_t portsc) { return (portsc >> 5) & 0xfu; }
constexpr uint32_t portSpeed(uint32_t portsc) { return (portsc >> 10) & 0xfu; }
// Extended capabilities: ID 7:0, next pointer 15:8 (in dwords); 1 legacy support, 2 supported protocol, 10 debug capability
constexpr uint32_t kXcapLegacy = 1, kXcapProtocol = 2, kXcapPower = 3, kXcapMsi = 5, kXcapDebug = 10, kXcapMax = 16;

// ------------------------------------------------------------------------------------- host mode: DWC3 side (LNX, SUN, H5)
// The register words the host switch (XhciHost.h) writes, offsets from the core base. LNX core.h/core.c/drd.c (behaviour only):
// a core leaving device mode has its device controller stopped (DCTL.RUN_STOP 0, DSTS.DEVCTRLHLT) and soft reset (DCTL.CSFTRST,
// which clears itself; DWC_usb31 1.90a and later may take > 50 ms, before 1.90a 50 ms more are needed before the PHY is touched);
// GCTL.CORESOFTRESET is pulsed for 100 ms on a role change only for DWC_usb3 and DWC_usb31 before 1.90a (GVERSION 0x3139302a);
// GUSB2PHYCFG.SUSPHY/ENBLSLPM and GUSB3PIPECTL.SUSPHY off (snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk on piano); then
// GCTL.PRTCAPDIR = 1. GUCTL.HSTINAUTORETRY (bit 14, a non-terminating retry on IN transaction errors): SUN's host session sets it
// with the stock UsbConfigDxe values, after mainline dwc3's host/OTG core init; the Ubuntu tree read here has no such write.
constexpr uint32_t kGsbusCfg0 = 0xc100, kGrxThrCfg = 0xc10c, kGctl = 0xc110, kGsts = 0xc118, kGsnpsid = 0xc120, kGuctl = 0xc12c,
                   kGversion = 0xc1a0, kGusb2PhyCfg = 0xc200, kGusb3PipeCtl = 0xc2c0, kGevntSiz = 0xc408, kDctl = 0xc704, kDsts = 0xc70c;
constexpr uint32_t kGrxThrCfgPktCntSel = 1u << 26;   // DWC_usb31/32 GRXTHRCFG.PKTCNTSEL: clear to unblock 11x SS bulk IN
constexpr uint32_t kDctlRunStop = 1u << 31, kDctlCsftrst = 1u << 30, kDctlUlstChngReqMask = 0xfu << 5;
constexpr uint32_t kDstsDevCtrlHlt = 1u << 22;
constexpr uint32_t kGevntSizIntMask = 1u << 31;
constexpr uint32_t kGuctlHstInAutoRetry = 1u << 14;
// GUCTL1.RESUME_OPMODE_HS_HOST (bit 10): the host keeps high-speed terminations through a resume, or the first packets after
// it can be sent with a bad CRC (LNX dwc3 core.c, snps,resume-hs-terminations, which sm8750.dtsi sets). Host role only.
// GUCTL1.PARKMODE_DISABLE_{FSLS,HS,SS} (bits 15..17): disable host park mode across speeds to avoid HS hub 0x1b stalls.
constexpr uint32_t kGuctl1 = 0xc11c, kGuctl1ResumeOpmodeHsHost = 1u << 10;
constexpr uint32_t kGuctl1ParkmodeDisableFsls = 1u << 15, kGuctl1ParkmodeDisableHs = 1u << 16, kGuctl1ParkmodeDisableSs = 1u << 17;
constexpr uint32_t kGuctl1ParkmodeDisable = kGuctl1ParkmodeDisableFsls | kGuctl1ParkmodeDisableHs | kGuctl1ParkmodeDisableSs;
// GCTL.DSBLCLKGTNG (kGctlDsblClkGtng) in host mode on DWC_usb31 2.00a, this SoC's core: a CSR read that coincides with the core's
// RAM clock gating entry times out (Synopsys STAR 4846132), so Linux turns the clock gating off on that version for a core that can
// be a host (LNX dwc3 core.c, dwc3_core_setup_global_control).
constexpr uint32_t kDwc31Version190a = 0x3139302a, kDwc31Version200a = 0x3230302a;
constexpr uint32_t kIpDwc3 = 0x5533, kIpDwc31 = 0x3331, kIpDwc32 = 0x3332;   // GSNPSID[31:16]

// ------------------------------------------------------------------------------------- host mode: xHCI side (XHCI 1.2, LNX)
// Operational registers beyond the survey's (from CAPLENGTH): the command ring control, the device context base array, CONFIG.
constexpr uint32_t kOpDnCtrl = 0x14, kOpCrcr = 0x18, kOpDcbaap = 0x30;
constexpr uint32_t kUsbCmdHcrst = 1u << 1, kUsbCmdInte = 1u << 2, kUsbCmdHsee = 1u << 3;
constexpr uint32_t kRtMfindex = 0x00;   // runtime +0: the microframe index (14 bits, a wrap every 2.048 s)
constexpr uint32_t kUsbStsHse = 1u << 2, kUsbStsEint = 1u << 3, kUsbStsPcd = 1u << 4;
constexpr uint32_t kCrcrRcs = 1u << 0, kCrcrCrr = 1u << 3;
// PORTSC beyond the survey's: the change bits are write-1-to-clear, PED is write-1-to-clear (a 1 disables the port), PR and WPR start
// a reset. A write keeps only the bits that are safe to write back (LNX xhci_port_state_to_neutral: the read-only and the
// read-write-sticky ones) and adds what it wants.
constexpr uint32_t kPortPlsMask = 0xfu << 5, kPortSpeedMask = 0xfu << 10, kPortPicMask = 3u << 14, kPortLws = 1u << 16,
                   kPortCsc = 1u << 17, kPortPec = 1u << 18, kPortWrc = 1u << 19, kPortOcc = 1u << 20, kPortPrc = 1u << 21,
                   kPortPlc = 1u << 22, kPortCec = 1u << 23, kPortCas = 1u << 24, kPortWce = 1u << 25, kPortWde = 1u << 26,
                   kPortWoe = 1u << 27, kPortDr = 1u << 30, kPortWpr = 1u << 31;
constexpr uint32_t kPortChangeBits = kPortCsc | kPortPec | kPortWrc | kPortOcc | kPortPrc | kPortPlc | kPortCec;
constexpr uint32_t kPortNeutral = kPortCcs | kPortOca | kPortPlsMask | kPortPp | kPortSpeedMask | kPortPicMask | kPortWce | kPortWde |
                                  kPortWoe | kPortDr;
// Runtime registers (from RTSOFF): interrupter 0 at +0x20.
constexpr uint32_t kRtIr0 = 0x20, kIrIman = 0x00, kIrImod = 0x04, kIrErstsz = 0x08, kIrErstba = 0x10, kIrErdp = 0x18;
// USB 2 link power management (L1). A supported protocol capability's dword 2 carries the protocol-defined bits 27:16; for USB 2,
// HLC (bit 19: hardware LPM) and BLC (bit 20: BESL LPM). A USB 2 port's PORTPMSC (PORTSC + 4): L1S 2:0, RWE 3, BESL 7:4, the L1
// device slot 15:8, HLE 16 (hardware LPM on); PORTHLPMC (PORTSC + 12): HIRDM 1:0, L1 timeout 9:2, BESLD 13:10. A host enables
// hardware LPM for a device only when the port has HLC and the device's USB 2.0 extension capability has LPM; Linux never does on
// this controller (sm8750.dtsi snps,usb2-lpm-disable: the xHCI's XHCI_HW_LPM_DISABLE).
constexpr uint32_t kProtoHlc = 1u << 19, kProtoBlc = 1u << 20;
constexpr uint32_t kPortPmsc = 0x04, kPortHlpmc = 0x0c, kPmscL1sMask = 7u, kPmscHle = 1u << 16;
constexpr uint32_t kImanIp = 1u << 0, kImanIe = 1u << 1, kErdpEhb = 1u << 3;
// HCSPARAMS2: the scratchpad buffers the controller asks for (Hi 25:21, Lo 31:27), ERST Max 7:4 (2^n entries).
constexpr uint32_t hcsScratchpads(uint32_t hcs2) { return ((hcs2 >> 27) & 0x1fu) | (((hcs2 >> 21) & 0x1fu) << 5); }
constexpr uint32_t hcsErstMax(uint32_t hcs2) { return 1u << ((hcs2 >> 4) & 0xfu); }
// TRBs: 16 bytes; control word: cycle 0, toggle cycle 1 (link), IOC 5, type 15:10. Events: completion code in dword 2 31:24;
// command completion: the command TRB's address in dwords 0/1, slot in dword 3 31:24; port status change: the port in dword 0 31:24.
enum : uint32_t { kTrbNormal = 1, kTrbLink = 6, kTrbNoopCmd = 23, kTrbTransferEvent = 32, kTrbCmdCompletion = 33,
                  kTrbPortStatusChange = 34, kTrbHostControllerEvent = 37 };
constexpr uint32_t kTrbCycle = 1u << 0, kTrbToggle = 1u << 1, kTrbIoc = 1u << 5;
constexpr uint32_t trbType(uint32_t control) { return (control >> 10) & 0x3fu; }
constexpr uint32_t trbTypeField(uint32_t type) { return (type & 0x3fu) << 10; }
constexpr uint32_t trbCompletion(uint32_t status) { return status >> 24; }
enum : uint32_t { kCcSuccess = 1, kCcTrbError = 5 };

// ------------------------------------------------------------------------------------ QMP USB3/DP combo PHY (SM8635 cliffs DT)
// ssphy@88e8000 (qcom,usb-ssphy-qmp-dp-combo), 12 KiB (0x3000), power domain USB3_DP_PHY_GDSC (GCC 0x50018), clocks aux 0x39060,
// com_aux 0x39064, usb3_pipe 0x39068, ref = TCSR USB3 clkref (0x01f40000 + 0xb1108).
// Verified from live-fdt.dts: DP_COM at +0, USB3 PCS at +0x1c00 (qcom,qmp-phy-reg-offset), DP PHY at +0x2a00 (0x88eaa00).
constexpr uint64_t kQmp = 0x088e8000;
constexpr uint32_t kQmpBytes = 0x3000;
constexpr uint32_t kDpComPhyMode = 0x00, kDpComSwReset = 0x04, kDpComPowerDown = 0x08, kDpComSwi = 0x0c, kDpComTypec = 0x10,
                   kDpComTypecPwrdn = 0x14, kDpComResetOvrd = 0x1c;
constexpr uint32_t kPhyModeUsb3 = 1u << 0, kPhyModeDp = 1u << 1;            // 1 USB3 only, 2 DP only (4 lanes), 3 USB3 + DP 2 lanes
constexpr uint32_t kTypecPortSelectVal = 1u << 0, kTypecPortSelectMux = 1u << 1, kTypecInvertCc = 1u << 2;   // VAL 1 = reverse
constexpr uint32_t kPcs = 0x1c00, kPcsSwReset = 0x00, kPcsStatus1 = 0x14, kPcsPowerDown = 0x40, kPcsStart = 0x44;
constexpr uint32_t kPcsPhyStatus = 1u << 6;                                 // PCS_STATUS1 bit 6: the PHY is not (yet) ready
constexpr uint32_t kDpPhy = 0x2a00, kDpPhyPdCtl = 0x18, kDpPhyMode = 0x1c;   // DP_PHY_MODE 0x5c normal, 0x4c reverse (LNX)

// --------------------------------------------------------------------------------------------------- PMIC Type-C block (LNX)
// PMIH010x (SID 7): the Type-C peripheral is the charger block + 0x600 (+0x300 more for SUBTYPE 0xba..0xc4), found by
// package/PianoPower/ChargerPmic.h (SUN's layout). Bit meanings from qcom_pmic_typec_port.c (same register offsets on piano).
constexpr uint8_t kTcSnkStatus = 0x06, kTcSrcStatus = 0x08, kTcSmState = 0x09, kTcSmStatus = 0x0a, kTcMisc = 0x0b,
                  kTcLegacy = 0x0d, kTcUusb = 0x0f, kTcRtStatus = 0x10, kTcModeCfg = 0x44, kTcVconn = 0x46, kTcCcout = 0x48;
// SNK_STATUS (we are the sink, a source's Rp seen): 3 default USB power, 2 1.5 A, 1 3.0 A, 0 short; 6:4 debug accessory currents
constexpr uint8_t kSnkRpStd = 1u << 3, kSnkRp1p5 = 1u << 2, kSnkRp3p0 = 1u << 1, kSnkRpShort = 1u << 0, kSnkDamMask = 0x70;
// SRC_STATUS (we are the source, a sink's termination seen): 3 Rd/open (a USB device), 2 Rd/Ra (a device behind a powered cable,
// VCONN), 1 Ra/open, 0 Ra/Ra (audio accessory), 4 debug accessory, 5 high battery
constexpr uint8_t kSrcRdOpen = 1u << 3, kSrcRdRa = 1u << 2, kSrcRaOpen = 1u << 1, kSrcRaRa = 1u << 0, kSrcDebug = 1u << 4;
// MISC_STATUS: 0 attached, 1 orientation (1 = CC2), 3 debounce done, 4 VBUS error, 5 VBUS detected, 6 source mode (we source),
// 7 water detected. SM_STATUS: 5 VBUS at vSafe5V, 6 at vSafe0V, 7 USBIN below LV. MODE_CFG: 2 source only, 1 sink only, 0 disabled,
// 4 try-sink, 3 try-source (0 in 2:0 = dual role). SUN: piano entering UEFI reads MODE_CFG 0x02 (sink only).
constexpr uint8_t kMiscAttached = 1u << 0, kMiscCc2 = 1u << 1, kMiscDebounced = 1u << 3, kMiscVbusError = 1u << 4,
                  kMiscVbus = 1u << 5, kMiscSourceMode = 1u << 6, kMiscWater = 1u << 7;
constexpr uint8_t kSmVsafe5v = 1u << 5, kSmVsafe0v = 1u << 6;
constexpr uint8_t kModeDisabled = 1u << 0, kModeSinkOnly = 1u << 1, kModeSourceOnly = 1u << 2, kModeTrySrc = 1u << 3,
                  kModeTrySnk = 1u << 4;

// ------------------------------------------------------------------------------------------- eUSB2 repeater (DT, LNX, SUN)
// pmih0108 SID 7 @0xfd00 (PPID 0x7fd, pianohw::kRepeaterPpid): status 0x08 / enable 0x46 (SUN: 0x80 / 0x80); host mode forces the
// 19.2 MHz clock: FORCE_EN_5 and FORCE_VAL_5 bit 6.
constexpr uint8_t kRepStatus = 0x08, kRepEnable = 0x46, kRepForceEn5 = 0xe8, kRepForceVal5 = 0xed, kRepForce19p2 = 1u << 6;

}  // namespace pianousbhost
