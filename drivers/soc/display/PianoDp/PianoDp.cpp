// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8635 (muyu / cliffs) USB-C DisplayPort Alt-Mode IOKit driver.
//
// Strictly gated behind opt-in boot-arg `piano-dp=1..3` (default 0):
//   piano-dp=0 (default): probe() returns nullptr; zero MMIO, I2C, GPIO, PMIC, or threads.
//   piano-dp=1: PMIC GLINK AltMode (0x800c PAN) + WCD939x AUX switch + AUX/DPCD/EDID.
//   piano-dp=2: Level 1 + QMP DP PHY v6.0.0 ("4nm-v1.1") + CR+EQ link training + TPG.
//   piano-dp=3: Level 2 + DPU 10.0.1 CTL_1/INTF_0 scanout + /arm-io/dispext0 hotplug.
//
// License note: Clean-room BSD-2-Clause-Patent implementation. NO GPL-2.0 QMP PHY
// analog register tables are included; live analog calibration hooks are injected
// via weak board symbols during hardware bringup.

#include "PianoDp.h"
#include "PianoDpBoard.h"
#include "PianoDpCore.h"
#include "Wcd939xAuxSwitch.h"
#include "DpFake.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
// Optional board-level providers (weak imports so PianoDp links standalone in early bringup).
int muyu_wcd_usbss_i2c_read(uint8_t addr, uint8_t reg, uint8_t *out) __attribute__((weak_import));
int muyu_wcd_usbss_i2c_write(uint8_t addr, uint8_t reg, uint8_t val) __attribute__((weak_import));
int muyu_wcd_usbss_set_supply(bool on, uint32_t uv) __attribute__((weak_import));
int muyu_wcd_usbss_set_reset(bool asserted) __attribute__((weak_import));
int muyu_qmp_dp_phy_cal_ops(void *ops_out, void *cal_out) __attribute__((weak_import));
int muyu_dp_vote_mdss_gdsc(bool on) __attribute__((weak_import));
int muyu_dp_vote_usb_phy_gdsc(bool on) __attribute__((weak_import));
int muyu_dp_vote_phy_supplies(bool on) __attribute__((weak_import));
int muyu_dp_vote_aux_clk(bool on) __attribute__((weak_import));
int muyu_dp_vote_link_clks(bool on) __attribute__((weak_import));
int muyu_dp_vote_pixel_clk(uint32_t pclk_half_khz, uint32_t link_rate_khz) __attribute__((weak_import));
void piano_ext_vblank_enable(bool on) __attribute__((weak_import));
void piano_dpu_release_dp_pipes(void) __attribute__((weak_import));
bool native_dpu_ubwc_ready(void) __attribute__((weak_import));
uint32_t native_dpu_ubwc_hbb(void) __attribute__((weak_import));
}

namespace {

using namespace pianodp;

#ifdef MUYU_PERIPHERAL_PROBE_ONLY
constexpr bool kDpProviders = false;
#else
constexpr bool kDpProviders = true;
#endif

struct MmioWin {
    IOMemoryMap *map = nullptr;
    uintptr_t    va  = 0u;
};

inline uint32_t rd32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

inline void wr32(uintptr_t base, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

bool mapWin(MmioWin &w, uint64_t pa, uint64_t size) {
    if (w.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, size);
    if (!mem) return false;
    w.map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0u;
    return w.va != 0u;
}

void unmapWin(MmioWin &w) {
    if (w.map) {
        w.map->release();
        w.map = nullptr;
    }
    w.va = 0u;
}

uint32_t dpBootArgLevel() {
#ifdef MUYU_PERIPHERAL_PROBE_ONLY
    return 0u; // no mode request, including from the C bridge
#else
    unsigned v = 0u;
    if (!PE_parse_boot_argn("piano-dp", &v, sizeof(v)) || v == 0u) return 0u;
    return v <= 3u ? v : 0u;
#endif
}

inline DpTiming toCoreTiming(const PianoDpTiming &t) {
    DpTiming m;
    m.pixelClockKhz = t.pixel_clock_khz;
    m.hActive = t.h_active;
    m.hBlank = t.h_blank;
    m.hFrontPorch = t.h_front_porch;
    m.hSyncWidth = t.h_sync_width;
    m.vActive = t.v_active;
    m.vBlank = t.v_blank;
    m.vFrontPorch = t.v_front_porch;
    m.vSyncWidth = t.v_sync_width;
    m.refreshHz = t.refresh_hz;
    m.hSyncNeg = t.h_sync_neg;
    m.vSyncNeg = t.v_sync_neg;
    m.preferred = t.preferred;
    return m;
}

inline PianoDpTiming toCTiming(const DpTiming &m) {
    PianoDpTiming t{};
    t.pixel_clock_khz = m.pixelClockKhz;
    t.h_active = m.hActive;
    t.h_blank = m.hBlank;
    t.h_front_porch = m.hFrontPorch;
    t.h_sync_width = m.hSyncWidth;
    t.v_active = m.vActive;
    t.v_blank = m.vBlank;
    t.v_front_porch = m.vFrontPorch;
    t.v_sync_width = m.vSyncWidth;
    t.refresh_hz = m.refreshHz;
    t.h_sync_neg = m.hSyncNeg;
    t.v_sync_neg = m.vSyncNeg;
    t.preferred = m.preferred;
    return t;
}

struct PianoDpState {
    IOLock *lock = nullptr;
    MmioWin dpAhb;
    MmioWin dpAux;
    MmioWin dpLink;
    MmioWin dpP0;
    MmioWin dpPhy;
    MmioWin mdss;

    DpController ctrl;
    AltModeEvent pendingAlt{};
    bool dirty = false;
    bool reprobeReq = false;
    bool teardownReq = false;
    bool tpgOnReq = false;
    bool tpgOffReq = false;
    bool stopping = false;
    int lastCtrl = 0;

    PianoDpHotplugCb extHotplugCb = nullptr;
    void *extHotplugCtx = nullptr;
    bool hotplugDisconnPending = false;
    bool hotplugConnPending = false;

    uint32_t dpuWidth = 0u;
    uint32_t dpuHeight = 0u;
    bool dpuDual = false;
    bool dpuUbwcActive = false;
    volatile uint32_t dpuActiveFlag = 0u;

    bool keepValid = false;
    bool keepResumed = false;
    bool resumeTaken = false;
    uint64_t keepSince = 0u;
    DpTiming keepMode{};
    uint8_t keepEdid[128]{};
};

static PianoDpState *volatile gDp = nullptr;
static volatile uint32_t gStarting = 0;
static volatile uint32_t gDpLevel = 0u;
static volatile uint32_t gPanEnSent = 0u;
static volatile uint32_t gPanEnAcked = 0u;
static volatile uint32_t gPanEnRetries = 0u;
static volatile uint32_t gPanRxCount = 0u;
static volatile uint32_t gPanAckSent = 0u;
static volatile uint32_t gEarlyAltValid = 0u;
static AltModeEvent gEarlyAlt{};

// ---- Polled AUX transport over SM8635 sde_dp (dp_ahb @ 0x0af54000, dp_aux @ 0x0af54200) ----
AuxStatus hwAuxXfer(void *ctx, bool native, bool isRead, uint32_t addr,
                    uint8_t *buf, uint8_t size, bool noStop) {
    auto *st = static_cast<PianoDpState *>(ctx);
    if (!st || !buf || !size || size > 16u) return AuxStatus::BadArg;
    if (!st->dpAhb.va || !st->dpAux.va) return AuxStatus::IoError;

    const uintptr_t ahb = st->dpAhb.va;
    const uintptr_t aux = st->dpAux.va;

    const uint32_t stale = rd32(ahb, board::kDpAhbIntrStatus) & board::kDpIntrAuxAll;
    if (stale) wr32(ahb, board::kDpAhbIntrStatus, stale << 1);

    uint8_t hdr[4];
    hdr[0] = static_cast<uint8_t>(((addr >> 16) & 0x0fu) | (isRead ? 0x10u : 0x00u));
    hdr[1] = static_cast<uint8_t>((addr >> 8) & 0xffu);
    hdr[2] = static_cast<uint8_t>(addr & 0xffu);
    hdr[3] = static_cast<uint8_t>(size - 1u);

    const unsigned txLen = isRead ? 0u : static_cast<unsigned>(size);
    for (unsigned i = 0; i < txLen + 4u; ++i) {
        const uint8_t b = (i < 4u) ? hdr[i] : buf[i - 4u];
        uint32_t reg = (static_cast<uint32_t>(b) << 8) & 0x0000ff00u;
        if (i == 0u) reg |= 0x80000000u;
        wr32(aux, board::kDpAuxData, reg);
    }

    uint32_t tc = 0x200u; // GO
    if (!native) {
        tc |= 0x100u; // I2C
        if (noStop) tc |= 0x800u;
    }
    wr32(aux, board::kDpAuxTransCtrl, tc);

    uint32_t stat = 0u;
    for (unsigned i = 0; i < 2500u; ++i) {
        stat = rd32(ahb, board::kDpAhbIntrStatus) & board::kDpIntrAuxAll;
        if (stat) break;
        IODelay(20);
    }
    if (stat) wr32(ahb, board::kDpAhbIntrStatus, stat << 1);
    wr32(aux, board::kDpAuxTransCtrl, rd32(aux, board::kDpAuxTransCtrl) & ~0x200u);

    if (!stat || (stat & (board::kDpIntrTimeout | board::kDpIntrAuxErr |
                          board::kDpIntrWrongAddr | board::kDpIntrWrongCnt))) {
        return AuxStatus::Timeout;
    }
    if (stat & (board::kDpIntrNackDefer | board::kDpIntrI2cDefer)) return AuxStatus::Defer;
    if (stat & board::kDpIntrI2cNack) return AuxStatus::Nack;
    if (!(stat & board::kDpIntrAuxDone)) return AuxStatus::IoError;

    if (isRead) {
        wr32(aux, board::kDpAuxData, 0x80000000u | 1u);
        (void)rd32(aux, board::kDpAuxData);
        for (unsigned i = 0; i < size; ++i) {
            buf[i] = static_cast<uint8_t>((rd32(aux, board::kDpAuxData) >> 8) & 0xffu);
        }
    }
    return AuxStatus::Ok;
}

void hwDelayUs(void *, uint32_t us) {
    if (us >= 1000u) IOSleep(us / 1000u);
    else if (us) IODelay(us);
}

// ---- DPU 10.0.1 CTL_1/INTF_0 helpers (LM_2/3, DMA3/4) ----
void writeSsppFrame(uintptr_t m, uint32_t dmaOff, const SsppFrameRegs &r, bool forceLinear) {
    wr32(m, dmaOff + board::kDpuSsppSrcSize,    r.srcSize);
    wr32(m, dmaOff + board::kDpuSsppSrcImgSize, r.srcImgSize);
    wr32(m, dmaOff + board::kDpuSsppSrcXy,      r.srcXy);
    wr32(m, dmaOff + board::kDpuSsppOutSize,    r.outSize);
    wr32(m, dmaOff + board::kDpuSsppOutXy,      r.outXy);
    wr32(m, dmaOff + board::kDpuSsppSrc0Addr,   r.src0Addr);
    wr32(m, dmaOff + board::kDpuSsppYStride0,   r.ystride0);
    wr32(m, dmaOff + board::kDpuSsppSrcFormat,  r.srcFormat);
    wr32(m, dmaOff + board::kDpuSsppUnpack,     r.unpackPattern);
    wr32(m, dmaOff + board::kDpuSsppConstColor, r.constColor);
    if (r.ubwcActive) {
        wr32(m, dmaOff + board::kDpuSsppSrc2Addr,   r.src2Addr);
        wr32(m, dmaOff + board::kDpuSsppYStride1,   r.ystride1);
        wr32(m, dmaOff + board::kDpuSsppUbwcStatic, r.ubwcStaticCtrl);
        wr32(m, dmaOff + board::kDpuSsppFetchCfg,   r.fetchConfig);
    } else if (forceLinear) {
        wr32(m, dmaOff + board::kDpuSsppSrc1Addr,   0u);
        wr32(m, dmaOff + board::kDpuSsppSrc2Addr,   0u);
        wr32(m, dmaOff + board::kDpuSsppSrc3Addr,   0u);
        wr32(m, dmaOff + board::kDpuSsppYStride1,   0u);
        wr32(m, dmaOff + board::kDpuSsppUbwcStatic, 0u);
        wr32(m, dmaOff + board::kDpuSsppFetchCfg,   r.fetchConfig);
        wr32(m, dmaOff + board::kDpuSsppUbwcErr,    board::kDpuUbwcErrClear);
    }
    wr32(m, dmaOff + board::kDpuSsppOpMode, r.opMode);
}

bool dpuStartLocked(PianoDpState *st, const DpTiming &mode, uint32_t iova, uint32_t stride, bool solidBlack) {
    const auto &s = st->ctrl.status();
    if (!kDpProviders || st->stopping || s.dpLevel != 3u || s.sleeping || !s.hpdState ||
        !s.dpActive || !s.trained || !s.edid.valid || !modeFitsLink(mode, s.linkLanes, s.linkRateKhz) ||
        findMode(s.edid.modes, s.edid.modeCount, mode) < 0 || !&piano_dpu_release_dp_pipes) return false;
    DpuPlan plan;
    if (!planDpuMode(mode, plan)) return false;
    const bool dual = plan.dualLm != 0u;
    const uint32_t linFetch = board::kDpuFetchCfgReset;
    SsppFrameRegs regsL, regsR;
    if (!computeSsppFrame(0u, 0u, plan.sliceLeft, plan.height, plan.width, plan.height,
                          iova, stride, solidBlack, nullptr, board::kDpuUbwcDefaultHbb,
                          linFetch, regsL)) {
        return false;
    }
    if (dual) {
        if (!computeSsppFrame(plan.sliceLeft, plan.sliceLeft, plan.sliceRight, plan.height,
                              plan.width, plan.height, iova, stride, solidBlack, nullptr,
                              board::kDpuUbwcDefaultHbb, linFetch, regsR)) {
            return false;
        }
    }
    // Validate both slices before stopping an existing scanout or taking
    // DMA3/4 away from the internal display.
    if (!mapWin(st->mdss, board::kMdssBase, board::kMdssSize)) return false;
    piano_dpu_release_dp_pipes();
    const uintptr_t m = st->mdss.va;
    wr32(m, board::kDpuIntf0MdssOff + 0x000u, 0u);
    writeSsppFrame(m, board::kDpuDma3MdssOff, regsL, true);
    if (dual) writeSsppFrame(m, board::kDpuDma4MdssOff, regsR, true);

    // LM_2 (and LM_3 when dual-LM) opaque stage-0 blend.
    wr32(m, board::kDpuLm2MdssOff + 0x000u, 0u);
    wr32(m, board::kDpuLm2MdssOff + 0x004u, (plan.height << 16) | plan.sliceLeft);
    wr32(m, board::kDpuLm2MdssOff + 0x024u, 0x00ff0000u);
    wr32(m, board::kDpuLm2MdssOff + 0x020u, 0x00000400u);
    if (dual) {
        wr32(m, board::kDpuLm3MdssOff + 0x000u, 1u << 31);
        wr32(m, board::kDpuLm3MdssOff + 0x004u, (plan.height << 16) | plan.sliceRight);
        wr32(m, board::kDpuLm3MdssOff + 0x024u, 0x00ff0000u);
        wr32(m, board::kDpuLm3MdssOff + 0x020u, 0x00000400u);
    }

    wr32(m, board::kDpuMerge3d2MdssOff + 0x004u, dual ? 3u : 0u);

    // INTF_0 widebus=1 timing engine.
    wr32(m, board::kDpuIntf0MdssOff + 0x008u, plan.hsyncCtl);
    wr32(m, board::kDpuIntf0MdssOff + 0x00cu, plan.vsyncPerF0);
    wr32(m, board::kDpuIntf0MdssOff + 0x014u, plan.vsyncPwF0);
    wr32(m, board::kDpuIntf0MdssOff + 0x03cu, plan.dispHctl);
    wr32(m, board::kDpuIntf0MdssOff + 0x01cu, plan.dispVstartF0);
    wr32(m, board::kDpuIntf0MdssOff + 0x024u, plan.dispVendF0);
    wr32(m, board::kDpuIntf0MdssOff + 0x040u, plan.dispHctl);
    wr32(m, board::kDpuIntf0MdssOff + 0x02cu, plan.actVstartF0);
    wr32(m, board::kDpuIntf0MdssOff + 0x034u, plan.actVendF0);
    wr32(m, board::kDpuIntf0MdssOff + 0x050u, plan.polCtl);
    wr32(m, board::kDpuIntf0MdssOff + 0x0a8u, 3u);
    wr32(m, board::kDpuIntf0MdssOff + 0x004u, (1u << 29) | (1u << 30));
    wr32(m, board::kDpuIntf0MdssOff + 0x090u, 0x2100u);
    wr32(m, board::kDpuIntf0MdssOff + 0x060u, 0x00000011u); // DATA_HCTL_EN | DATABUS_WIDEN
    wr32(m, board::kDpuIntf0MdssOff + 0x064u, plan.dispHctl);

    // CTL_1 active path (DPU 10.0.1).
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlTop, 0xf0000000u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlMerge3dActive, plan.merge3dActive);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlIntfActive, 1u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlIntfMaster, 1u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlFetchActive, plan.fetchPipeActive);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlMerge3dFlush, 1u << 2);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlIntfFlush, 1u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlPeriphFlush, 1u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlFlush, plan.ctlFlushStart);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlStart, 1u);

    wr32(m, board::kDpuIntf0MdssOff + 0x000u, 1u);
    if (kDpProviders && &piano_ext_vblank_enable) piano_ext_vblank_enable(true);

    st->dpuWidth = plan.width;
    st->dpuHeight = plan.height;
    st->dpuDual = dual;
    st->dpuUbwcActive = false;
    __atomic_store_n(&st->dpuActiveFlag, 1u, __ATOMIC_RELEASE);
    return true;
}

void dpuStopLocked(PianoDpState *st) {
    if (!__atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) || !st->mdss.va) {
        __atomic_store_n(&st->dpuActiveFlag, 0u, __ATOMIC_RELEASE);
        return;
    }
    if (kDpProviders && &piano_ext_vblank_enable) piano_ext_vblank_enable(false);
    const uintptr_t m = st->mdss.va;
    wr32(m, board::kDpuIntf0MdssOff + 0x000u, 0u);
    IODelay(20000);
    wr32(m, board::kDpuMerge3d2MdssOff + 0x004u, 0u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlFetchActive, 0u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlMerge3dActive, 0u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlIntfActive, 0u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlIntfMaster, 0u);
    wr32(m, board::kDpuCtl1MdssOff + board::kDpuCtlFlush,
         board::kDpuFlushDma3 | board::kDpuFlushDma4 | board::kDpuFlushLm2 | board::kDpuFlushLm3 |
         board::kDpuFlushMerge3d | board::kDpuFlushIntf | board::kDpuFlushCtl);
    st->dpuDual = false;
    st->dpuUbwcActive = false;
    __atomic_store_n(&st->dpuActiveFlag, 0u, __ATOMIC_RELEASE);
}

void dispatchPendingHotplug(PianoDpState *st) {
    IOLockLock(st->lock);
    const bool disconn = st->hotplugDisconnPending;
    const bool conn = st->hotplugConnPending;
    const PianoDpHotplugCb cb = st->extHotplugCb;
    void *ctx = st->extHotplugCtx;
    st->hotplugDisconnPending = false;
    st->hotplugConnPending = false;
    IOLockUnlock(st->lock);
    if (!cb) return;
    if (disconn) cb(false, ctx);
    if (conn) cb(true, ctx);
}

void dpWorker(void *param, wait_result_t) {
    auto *st = static_cast<PianoDpState *>(param);
    thread_set_thread_name(current_thread(), "piano-dp");

    for (;;) {
        IOLockLock(st->lock);
        if (st->stopping) {
            IOLockUnlock(st->lock);
            break;
        }
        const bool dirty = st->dirty;
        const bool reprobe = st->reprobeReq;
        const bool tear = st->teardownReq;
        const AltModeEvent ev = st->pendingAlt;
        st->dirty = st->reprobeReq = st->teardownReq = false;
        st->tpgOnReq = st->tpgOffReq = false;

        if (tear) {
            dpuStopLocked(st);
            st->ctrl.sleepQuiesce();
            IOLockUnlock(st->lock);
            dispatchPendingHotplug(st);
            IOSleep(100);
            continue;
        }
        if (dirty || reprobe) {
            (void)st->ctrl.handleAltModeEvent(ev);
        }
        if (__atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) != 0u && st->mdss.va) {
            // Non-destructively sample INTF_0 sticky underrun latch bit alongside worker ticks (sqlsec 049a950).
            const uint32_t intrStatus = rd32(st->mdss.va, board::kDpuTopIntrStatusMdssOff);
            (void)st->ctrl.sampleUnderrunStatus(intrStatus, board::kDpuIntrIntf0Underrun);
        }
        IOLockUnlock(st->lock);
        dispatchPendingHotplug(st);
        IOSleep(100);
    }
    thread_terminate(current_thread());
}

bool initControllerBindings(PianoDpState *st, uint32_t lvl) {
    if (!kDpProviders || !&muyu_wcd_usbss_i2c_read || !&muyu_wcd_usbss_i2c_write ||
        !&muyu_wcd_usbss_set_supply || !&muyu_wcd_usbss_set_reset || !&muyu_qmp_dp_phy_cal_ops ||
        !&muyu_dp_vote_mdss_gdsc || !&muyu_dp_vote_usb_phy_gdsc || !&muyu_dp_vote_phy_supplies ||
        !&muyu_dp_vote_aux_clk) return false;
    if (lvl >= 2u && (!&muyu_dp_vote_link_clks || !&muyu_dp_vote_pixel_clk)) return false;
    if (lvl == 3u && !&piano_dpu_release_dp_pipes) return false;
    Wcd939xIo wcdIo;
    wcdIo.i2cRead = [](void *, uint8_t addr, uint8_t reg, uint8_t *out) -> int {
        return (kDpProviders && &muyu_wcd_usbss_i2c_read) ? muyu_wcd_usbss_i2c_read(addr, reg, out) : -1;
    };
    wcdIo.i2cWrite = [](void *, uint8_t addr, uint8_t reg, uint8_t val) -> int {
        return (kDpProviders && &muyu_wcd_usbss_i2c_write) ? muyu_wcd_usbss_i2c_write(addr, reg, val) : -1;
    };
    wcdIo.setSupply = [](void *, bool on, uint32_t uv) -> int {
        return (kDpProviders && &muyu_wcd_usbss_set_supply) ? muyu_wcd_usbss_set_supply(on, uv) : -1;
    };
    wcdIo.setReset = [](void *, bool asserted) -> int {
        return (kDpProviders && &muyu_wcd_usbss_set_reset) ? muyu_wcd_usbss_set_reset(asserted) : -1;
    };
    wcdIo.delayUs = hwDelayUs;

    AuxBus aux;
    aux.ctx = st;
    aux.xfer = hwAuxXfer;
    aux.delayUs = hwDelayUs;

    QmpDpPhyOps phyOps;
    QmpDpPhyCalParams phyCal;
    phyOps.ctx = st;
    phyOps.writeAuxCfg = [](void *c, uint16_t off, uint8_t val) -> int {
        auto *s = static_cast<PianoDpState *>(c);
        if (!s->dpPhy.va) return -1;
        wr32(s->dpPhy.va, off, val);
        return 0;
    };
    if (muyu_qmp_dp_phy_cal_ops(&phyOps, &phyCal) != 0 ||
        !phyOps.enableAuxBias || !phyOps.writeAuxCfg || !phyOps.powerOff) return false;
    if (lvl >= 2u && (!phyOps.configurePll || !phyOps.waitPllLock ||
                      !phyOps.enableLanes || !phyOps.setSwingPre)) return false;

    VoteOps votes;
    votes.setMdssGdsc = [](void *, bool on) -> int {
        return (kDpProviders && &muyu_dp_vote_mdss_gdsc) ? muyu_dp_vote_mdss_gdsc(on) : -1;
    };
    votes.setUsbPhyGdsc = [](void *, bool on) -> int {
        return (kDpProviders && &muyu_dp_vote_usb_phy_gdsc) ? muyu_dp_vote_usb_phy_gdsc(on) : -1;
    };
    votes.setPhySupplies = [](void *, bool on) -> int {
        return (kDpProviders && &muyu_dp_vote_phy_supplies) ? muyu_dp_vote_phy_supplies(on) : -1;
    };
    votes.setAuxClk = [](void *, bool on) -> int {
        return (kDpProviders && &muyu_dp_vote_aux_clk) ? muyu_dp_vote_aux_clk(on) : -1;
    };
    votes.setLinkClks = [](void *, bool on) -> int {
        return (kDpProviders && &muyu_dp_vote_link_clks) ? muyu_dp_vote_link_clks(on) : -1;
    };
    votes.setPixelClk = [](void *, uint32_t pclkHalf, uint32_t lclk) -> int {
        return (kDpProviders && &muyu_dp_vote_pixel_clk) ? muyu_dp_vote_pixel_clk(pclkHalf, lclk) : -1;
    };
    // MuyuPower owns UCSI and PAN. A display event must not enqueue a
    // second, independent request to change the current USB data role.

    ScanoutOps scanout;
    scanout.ctx = st;
    scanout.start = [](void *c, const DpTiming &mode, const DpuPlan &, bool) -> bool {
        return dpuStartLocked(static_cast<PianoDpState *>(c), mode, 0u, mode.hActive * 4u, true);
    };
    scanout.stop = [](void *c) {
        dpuStopLocked(static_cast<PianoDpState *>(c));
    };

    st->ctrl.configure(static_cast<uint8_t>(lvl), wcdIo, aux, phyOps, votes, scanout, phyCal);
    st->ctrl.setHotplugCb([](bool connected, void *c) {
        auto *s = static_cast<PianoDpState *>(c);
        if (connected) {
            s->hotplugConnPending = true;
        } else {
            s->hotplugDisconnPending = true;
            s->hotplugConnPending = false;
        }
    }, st);
    return true;
}

}  // namespace

// ---- IOKit IOService shell (declines cleanly unless piano-dp=1..3) ----
class PianoDp : public IOService {
    OSDeclareDefaultStructors(PianoDp)
public:
    IOService *probe(IOService *provider, SInt32 *score) override {
        if (!IOService::probe(provider, score)) return nullptr;
#ifndef MUYU_PERIPHERAL_PROBE_ONLY
        if (dpBootArgLevel() == 0u) return nullptr;
#endif
        return this;
    }

    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
#ifdef MUYU_PERIPHERAL_PROBE_ONLY
        // A passive boot must not request the mux, modify the PHY or
        // negotiate UCSI. Only the existing USB owner can observe HPD.
        setProperty("piano-dp-probe-only", true);
        setProperty("piano-dp-level", 0ULL, 32);
        setProperty("piano-dp-board-io-enabled", kDpProviders);
        setProperty("dp-phy-revision", board::kQmpPllRevision);
        setProperty("dp-aux-switch", "wcd939x");
        setProperty("piano-dp-max-pclk-khz", static_cast<unsigned long long>(board::kDpMaxPclkKhz), 32);
        registerService();
        return true;
#endif
        const uint32_t lvl = dpBootArgLevel();
        if (lvl == 0u) return false;
        setProperty("piano-dp-level", static_cast<unsigned long long>(lvl), 32);
        setProperty("dp-phy-revision", board::kQmpPllRevision);
        setProperty("dp-aux-switch", "wcd939x");
        piano_dp_probe();
        if (piano_dp_level() != lvl) {
            IOService::stop(provider);
            return false;
        }
        registerService();
        return true;
    }

    void stop(IOService *provider) override {
        if (PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE)) {
            if (st->lock) {
                IOLockLock(st->lock);
                st->stopping = true;
                IOLockUnlock(st->lock);
            }
        }
        piano_dp_sleep_quiesce();
        IOService::stop(provider);
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        if (ordinal == 0u) piano_dp_sleep_quiesce();
        else piano_dp_sleep_wake();
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(PianoDp, IOService)

extern "C" {

void piano_dp_probe(void) {
    const uint32_t lvl = dpBootArgLevel();
    if (lvl == 0u) return;
    if (__atomic_load_n(&gDp, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&gStarting, 1u, __ATOMIC_ACQ_REL)) return;
    if (__atomic_load_n(&gDp, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gStarting, 0u, __ATOMIC_RELEASE);
        return;
    }
    // Construct the C++ defaults, notably the straight lane map, before
    // binding any provider. Keep the unpublished state local until all
    // required mappings and the worker are live.
    auto *st = new PianoDpState{};
    thread_t th = nullptr;
    if (st && (st->lock = IOLockAlloc()) && initControllerBindings(st, lvl) &&
        mapWin(st->dpAhb, board::kDpAhbBase, board::kDpAhbSize) &&
        mapWin(st->dpAux, board::kDpAuxBase, board::kDpAuxSize) &&
        mapWin(st->dpPhy, board::kDpPhyBase, board::kDpPhySize) &&
        (lvl == 1u || (mapWin(st->dpLink, board::kDpLinkBase, board::kDpLinkSize) &&
                       mapWin(st->dpP0, board::kDpP0Base, board::kDpP0Size)))) {
        IOLockLock(st->lock);
        if (kernel_thread_start(dpWorker, st, &th) == KERN_SUCCESS && th) {
            __atomic_store_n(&gDp, st, __ATOMIC_RELEASE);
            __atomic_store_n(&gDpLevel, lvl, __ATOMIC_RELEASE);
            if (__atomic_exchange_n(&gEarlyAltValid, 0u, __ATOMIC_ACQ_REL)) {
                st->pendingAlt = gEarlyAlt;
                st->dirty = true;
            }
            IOLockUnlock(st->lock);
            thread_deallocate(th);
            __atomic_store_n(&gStarting, 0u, __ATOMIC_RELEASE);
            IOLog("PianoDp: started lvl=%u phy=%s max_pclk=%u max_lclk=%u\n",
                  lvl, board::kQmpPllRevision, board::kDpMaxPclkKhz, board::kDpMaxLclkKhz);
            return;
        }
        IOLockUnlock(st->lock);
    }
    if (st) {
        unmapWin(st->dpP0);
        unmapWin(st->dpLink);
        unmapWin(st->dpPhy);
        unmapWin(st->dpAux);
        unmapWin(st->dpAhb);
        if (st->lock) IOLockFree(st->lock);
        delete st;
    }
    __atomic_store_n(&gEarlyAltValid, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStarting, 0u, __ATOMIC_RELEASE);
}

uint32_t piano_dp_level(void) {
    return __atomic_load_n(&gDpLevel, __ATOMIC_ACQUIRE);
}

uint32_t piano_dp_altmode_start(uint8_t out[24]) {
    if (!out || (!__atomic_load_n(&gDpLevel, __ATOMIC_ACQUIRE) && !dpBootArgLevel())) return 0u;
    return encodePanEnable(out);
}

bool piano_dp_altmode_is_acked(void) {
    return __atomic_load_n(&gPanEnAcked, __ATOMIC_ACQUIRE) != 0u;
}

void piano_dp_altmode_note_sent(uint32_t retries) {
    __atomic_store_n(&gPanEnSent, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanEnRetries, retries, __ATOMIC_RELEASE);
}

void piano_dp_altmode_reset_link(void) {
    __atomic_store_n(&gPanEnSent, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanEnAcked, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPanEnRetries, 0u, __ATOMIC_RELEASE);
}

uint32_t piano_dp_ucsi_build_set_uor_dfp(uint8_t out[64]) {
    if (!out) return 0u;
    return encodeUcsiSetUorDfp(out, 1u);
}

uint32_t piano_dp_altmode_receive(const uint8_t *data, uint32_t length, uint8_t out[24]) {
    if (!__atomic_load_n(&gDpLevel, __ATOMIC_ACQUIRE) && !dpBootArgLevel()) return 0u;
    __atomic_fetch_add(&gPanRxCount, 1u, __ATOMIC_RELAXED);
    AltModeEvent ev;
    const AltDecodeResult kind = decodeAltMode(data, length, ev);
    if (kind == AltDecodeResult::Ack) {
        __atomic_store_n(&gPanEnAcked, 1u, __ATOMIC_RELEASE);
        return 0u;
    }
    if (kind != AltDecodeResult::Notify) return 0u;
    // Muyu's PMIC provider uses 32-byte owner-0x800c indications on port
    // zero. A short ACK-able observation cannot replace an active route.
    if (ev.portIdx != 0u || ev.isLegacy || length != 32u || le32(data + 4) != kAltModeMsgNotify) return 0u;
    ev.svid = static_cast<uint16_t>(le32(data + 8) >> 16);

    __atomic_store_n(&gPanEnAcked, 1u, __ATOMIC_RELEASE);
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (st && st->lock) {
        IOLockLock(st->lock);
        st->pendingAlt = ev;
        st->dirty = true;
        IOLockUnlock(st->lock);
    } else {
        gEarlyAlt = ev;
        __atomic_store_n(&gEarlyAltValid, 1u, __ATOMIC_RELEASE);
    }
    if (!out) return 0u;
    __atomic_fetch_add(&gPanAckSent, 1u, __ATOMIC_RELAXED);
    return encodePanAck(out, ev.portIdx);
}

size_t piano_dp_format_report(char *out, size_t capacity) {
    if (!out || capacity == 0u) return 0u;
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    StatusSnapshot snap{};
    if (st && st->lock) {
        IOLockLock(st->lock);
        snap = st->ctrl.status();
        IOLockUnlock(st->lock);
    }
    return formatStatus(out, capacity, snap);
}

int piano_dp_control(int set, int value) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return -1;
    if (!set) return st->lastCtrl;
    if (value < 0 || value > 5) return -2;
    IOLockLock(st->lock);
    st->lastCtrl = value;
    if (value == 1) st->reprobeReq = true;
    else if (value == 3) st->teardownReq = true;
    else if (value == 4) st->tpgOnReq = true;
    else if (value == 5) st->tpgOffReq = true;
    IOLockUnlock(st->lock);
    return 0;
}

bool piano_dp_is_ready(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return false;
    IOLockLock(st->lock);
    const bool ready = st->ctrl.status().trained != 0u && st->ctrl.status().dpActive != 0u;
    IOLockUnlock(st->lock);
    return ready;
}

bool piano_dp_is_active(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return false;
    IOLockLock(st->lock);
    const bool active = st->ctrl.status().dpActive != 0u;
    IOLockUnlock(st->lock);
    return active;
}

unsigned piano_dp_get_edid(uint8_t *out, unsigned max_bytes) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !out || !max_bytes) return 0u;
    IOLockLock(st->lock);
    unsigned n = st->ctrl.status().edidBytes;
    if (n > 512u) n = 512u;
    if (n > max_bytes) n = max_bytes;
    if (n) memcpy(out, st->ctrl.edidRaw(), n);
    IOLockUnlock(st->lock);
    return n;
}

unsigned piano_dp_get_modes(struct PianoDpTiming *out, unsigned max_modes) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !out || !max_modes) return 0u;
    IOLockLock(st->lock);
    const EdidInfo &edid = st->ctrl.status().edid;
    unsigned n = 0;
    for (unsigned i = 0; i < edid.modeCount && n < max_modes; ++i) {
        if (st->ctrl.canPublish(edid.modes[i])) out[n++] = toCTiming(edid.modes[i]);
    }
    IOLockUnlock(st->lock);
    return n;
}

bool piano_dp_get_active_mode(struct PianoDpTiming *out) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !out) return false;
    IOLockLock(st->lock);
    const bool ok = st->ctrl.status().activeModeValid != 0u;
    if (ok) *out = toCTiming(st->ctrl.status().activeMode);
    IOLockUnlock(st->lock);
    return ok;
}

bool piano_dp_get_resume_mode(struct PianoDpTiming *out) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !out) return false;
    IOLockLock(st->lock);
    const bool same = st->keepValid && st->ctrl.status().edidBytes >= sizeof(st->keepEdid) &&
                      memcmp(st->keepEdid, st->ctrl.edidRaw(), sizeof(st->keepEdid)) == 0;
    if (same) *out = toCTiming(st->keepMode);
    st->resumeTaken = same;
    IOLockUnlock(st->lock);
    return same;
}

bool piano_dp_set_mode(const struct PianoDpTiming *mode, bool enable_tpg) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !mode) return false;
    IOLockLock(st->lock);
    const DpTiming want = toCoreTiming(*mode);
    const bool ok = !st->stopping && st->ctrl.switchMode(want, enable_tpg);
    IOLockUnlock(st->lock);
    if (!ok) dispatchPendingHotplug(st);
    return ok;
}

void piano_dp_get_identity(char mfg_out[4], uint16_t *prod_out, uint8_t *w_cm_out,
                           uint8_t *h_cm_out, char name_out[16]) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return;
    IOLockLock(st->lock);
    const EdidInfo &edid = st->ctrl.status().edid;
    if (mfg_out) memcpy(mfg_out, edid.mfg, 4u);
    if (prod_out) *prod_out = edid.productId;
    if (w_cm_out) *w_cm_out = edid.widthCm;
    if (h_cm_out) *h_cm_out = edid.heightCm;
    if (name_out) memcpy(name_out, edid.name, 16u);
    IOLockUnlock(st->lock);
}

void piano_dp_set_hotplug_cb(PianoDpHotplugCb cb, void *ctx) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return;
    IOLockLock(st->lock);
    st->extHotplugCb = cb;
    st->extHotplugCtx = ctx;
    const bool ready = (cb != nullptr && st->ctrl.status().hotplugReported != 0u);
    IOLockUnlock(st->lock);
    if (ready) cb(true, ctx);
}

uint32_t piano_dp_max_pclk_khz(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return 0u;
    IOLockLock(st->lock);
    const uint32_t cap = st->ctrl.activeClockLimit();
    IOLockUnlock(st->lock);
    return cap;
}

bool piano_dp_dpu_start(const struct PianoDpTiming *mode, uint32_t iova, uint32_t stride, bool solid_black) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !mode) return false;
    IOLockLock(st->lock);
    const DpTiming m = toCoreTiming(*mode);
    const bool ok = st->ctrl.canScanOut(m) && dpuStartLocked(st, m, iova, stride, solid_black);
    if (ok) {
        st->keepMode = m;
        memcpy(st->keepEdid, st->ctrl.edidRaw(), sizeof(st->keepEdid));
        st->keepSince = mach_absolute_time();
        st->keepResumed = st->resumeTaken;
        st->resumeTaken = false;
        st->keepValid = (st->ctrl.status().edidBytes >= sizeof(st->keepEdid));
    }
    IOLockUnlock(st->lock);
    return ok;
}

bool piano_dp_dpu_flip_ubwc(uint32_t iova, uint32_t stride, uint32_t width, uint32_t height,
                            bool solid_black, const struct PianoDpUbwc *ubwc) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return false;
    IOLockLock(st->lock);
    const bool active = __atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) != 0u;
    if (!active || !st->mdss.va || st->stopping || !st->ctrl.canScanOut(st->ctrl.status().activeMode) ||
        (width && width != st->dpuWidth) || (height && height != st->dpuHeight)) {
        IOLockUnlock(st->lock);
        return false;
    }
    const bool wantUbwc = (!solid_black && ubwc && ubwc->active != 0u);
    if (wantUbwc && !(kDpProviders && &native_dpu_ubwc_ready && native_dpu_ubwc_ready())) {
        IOLockUnlock(st->lock);
        return false;
    }
    const uint32_t hbb = (wantUbwc && kDpProviders && &native_dpu_ubwc_hbb)
        ? native_dpu_ubwc_hbb() : board::kDpuUbwcDefaultHbb;
    UbwcDesc u{};
    if (wantUbwc) {
        u.active = 1u;
        u.pixelOffset = ubwc->pixel_offset;
        u.pixelPitch = ubwc->pixel_pitch;
        u.flagPitch = ubwc->flag_pitch;
        u.totalBytes = ubwc->total_bytes;
    }
    const uint32_t w = width ? width : st->dpuWidth;
    const uint32_t h = height ? height : st->dpuHeight;
    const uint32_t sliceL = st->dpuDual ? (w / 2u) : w;
    SsppFrameRegs regsL, regsR;
    if (!computeSsppFrame(0u, 0u, sliceL, h, w, h, iova, stride, solid_black,
                          wantUbwc ? &u : nullptr, hbb, board::kDpuFetchCfgReset, regsL)) {
        IOLockUnlock(st->lock);
        return false;
    }
    const bool cleanLin = (!wantUbwc && st->dpuUbwcActive);
    uint32_t flush = board::kDpuFlushDma3 | board::kDpuFlushLm2 | board::kDpuFlushCtl;
    if (st->dpuDual) {
        if (!computeSsppFrame(sliceL, sliceL, w - sliceL, h, w, h, iova, stride, solid_black,
                              wantUbwc ? &u : nullptr, hbb, board::kDpuFetchCfgReset, regsR)) {
            IOLockUnlock(st->lock);
            return false;
        }
        flush |= board::kDpuFlushDma4 | board::kDpuFlushLm3;
    }
    writeSsppFrame(st->mdss.va, board::kDpuDma3MdssOff, regsL, cleanLin);
    if (st->dpuDual) writeSsppFrame(st->mdss.va, board::kDpuDma4MdssOff, regsR, cleanLin);
    wr32(st->mdss.va, board::kDpuCtl1MdssOff + board::kDpuCtlFlush, flush);
    st->dpuUbwcActive = wantUbwc;
    IOLockUnlock(st->lock);
    return true;
}

bool piano_dp_dpu_flip(uint32_t iova, uint32_t stride, uint32_t width, uint32_t height, bool solid_black) {
    return piano_dp_dpu_flip_ubwc(iova, stride, width, height, solid_black, nullptr);
}

void piano_dp_dpu_stop(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return;
    IOLockLock(st->lock);
    dpuStopLocked(st);
    IOLockUnlock(st->lock);
}

uint32_t piano_dp_dpu_frame_count(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !__atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) || !st->mdss.va) return 0u;
    return rd32(st->mdss.va, board::kDpuIntf0MdssOff + 0x0acu);
}

bool piano_dp_dpu_flush_pending(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !__atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) || !st->mdss.va) return false;
    return (rd32(st->mdss.va, board::kDpuCtl1MdssOff + board::kDpuCtlFlush) &
            (board::kDpuFlushDma3 | board::kDpuFlushDma4)) != 0u;
}

bool piano_dp_dpu_is_active(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    return st && __atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) != 0u;
}

bool piano_dp_dpu_underrun_latched(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock || !__atomic_load_n(&st->dpuActiveFlag, __ATOMIC_ACQUIRE) || !st->mdss.va) return false;
    IOLockLock(st->lock);
    const uint32_t status = rd32(st->mdss.va, board::kDpuTopIntrStatusMdssOff);
    const bool latched = st->ctrl.sampleUnderrunStatus(status, board::kDpuIntrIntf0Underrun);
    IOLockUnlock(st->lock);
    return latched;
}

uint32_t piano_dp_dpu_underrun_samples(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return 0u;
    IOLockLock(st->lock);
    const uint32_t samples = st->ctrl.status().underrunSamples;
    IOLockUnlock(st->lock);
    return samples;
}

bool piano_dp_ubwc_covers_c(uint32_t total_bytes, uint32_t pixel_offset,
                            uint32_t pixel_pitch, uint32_t flag_pitch,
                            uint32_t width, uint32_t height) {
    return ubwcCovers(total_bytes, pixel_offset, pixel_pitch, flag_pitch, width, height);
}

int piano_dp_find_mode_c(const struct PianoDpTiming *modes, unsigned count,
                         const struct PianoDpTiming *want) {
    if (!modes || !want) return -1;
    const DpTiming target = toCoreTiming(*want);
    for (unsigned i = 0; i < count; ++i) {
        const DpTiming cur = toCoreTiming(modes[i]);
        if (sameTiming(cur, target)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool piano_dp_set_sink_power(bool on) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return false;
    IOLockLock(st->lock);
    const AuxBus aux{st, hwAuxXfer, hwDelayUs};
    const bool ok = st->ctrl.status().dpcdOk != 0u &&
                    auxDpcdWriteByte(aux, nullptr, kDpcdSetPower, on ? 0x01u : 0x02u);
    IOLockUnlock(st->lock);
    return ok;
}

void piano_dp_sleep_quiesce(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return;
    IOLockLock(st->lock);
    st->ctrl.sleepQuiesce();
    IOLockUnlock(st->lock);
    dispatchPendingHotplug(st);
    IOLog("PianoDp: sleep quiesced\n");
}

void piano_dp_sleep_wake(void) {
    PianoDpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!st || !st->lock) return;
    IOLockLock(st->lock);
    (void)st->ctrl.sleepWake();
    IOLockUnlock(st->lock);
    dispatchPendingHotplug(st);
}

}  // extern "C"
