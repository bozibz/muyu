// SPDX-License-Identifier: BSD-2-Clause-Patent
// Test the controller's real extern "C" bridge. All maps refer to this
// process's zeroed byte array; no driver or peripheral is opened.
#define PIANO_DP_FAKE_HW 1
#include "DpFakeHw.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#ifndef __APPLE__
#define weak_import weak
#endif

using SInt32 = int32_t;
using IOReturn = int32_t;
using wait_result_t = int;
using thread_t = void *;
constexpr int kIOReturnSuccess = 0, KERN_SUCCESS = 0;
constexpr int kIOMapAnywhere = 1, kIOMapInhibitCache = 2;
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, parent)
static unsigned level, locks, frees, maps, unmapped, threads, claims, denyMap;
static bool calibrated = false;
static uint32_t shadow[pianodp::board::kMdssSize / 4u];
struct IOMemoryMap {
    void release() { ++unmapped; }
    uintptr_t getVirtualAddress() { return reinterpret_cast<uintptr_t>(shadow); }
};
struct IODeviceMemory {
    static IODeviceMemory *withRange(uint64_t base, uint64_t size) {
        ++maps;
        if (denyMap && maps == denyMap) return nullptr;
        assert(base && size && size <= sizeof shadow);
        static IODeviceMemory mem;
        return &mem;
    }
    IOMemoryMap *map(int) { static IOMemoryMap m; return &m; }
    void release() {}
};
struct IOLock { bool locked = false; };
IOLock *IOLockAlloc() { static IOLock lock; ++locks; return &lock; }
void IOLockFree(IOLock *lock) { assert(lock && !lock->locked); ++frees; }
void IOLockLock(IOLock *lock) { assert(lock && !lock->locked); lock->locked = true; }
void IOLockUnlock(IOLock *lock) { assert(lock && lock->locked); lock->locked = false; }
struct IOService {
    bool registered = false, probeOnly = false, boardIO = true;
    virtual IOService *probe(IOService *, SInt32 *) { return this; }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    virtual int setPowerState(unsigned long, IOService *) { return 0; }
    void setProperty(const char *key, bool value) {
        if (!strcmp(key, "piano-dp-probe-only")) probeOnly = value;
        if (!strcmp(key, "piano-dp-board-io-enabled")) boardIO = value;
    }
    void setProperty(const char *, const char *) {}
    void setProperty(const char *, unsigned long long, unsigned) {}
    void registerService() { registered = true; }
};
bool PE_parse_boot_argn(const char *key, unsigned *out, size_t n) {
    assert(!strcmp(key, "piano-dp") && n == sizeof *out);
    *out = level;
    return true;
}
thread_t current_thread() { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
void thread_terminate(thread_t) {}
void thread_deallocate(thread_t) {}
int kernel_thread_start(void (*)(void *, int), void *, thread_t *) { ++threads; return -1; }
void IOSleep(uint32_t) {}
void IODelay(uint32_t) {}
void IOLog(const char *, ...) {}
uint64_t mach_absolute_time() { return 1000; }

#include "../PianoDp.cpp"
extern "C" void piano_dpu_release_dp_pipes(void) { ++claims; }
extern "C" void piano_ext_vblank_enable(bool) {}
extern "C" bool native_dpu_ubwc_ready(void) { return false; }
extern "C" uint32_t native_dpu_ubwc_hbb(void) { return 16; }
extern "C" int muyu_wcd_usbss_i2c_read(uint8_t,uint8_t,uint8_t *) { std::abort(); }
extern "C" int muyu_wcd_usbss_i2c_write(uint8_t,uint8_t,uint8_t) { std::abort(); }
extern "C" int muyu_wcd_usbss_set_supply(bool,uint32_t) { std::abort(); }
extern "C" int muyu_wcd_usbss_set_reset(bool) { std::abort(); }
extern "C" int muyu_dp_vote_mdss_gdsc(bool) { std::abort(); }
extern "C" int muyu_dp_vote_usb_phy_gdsc(bool) { std::abort(); }
extern "C" int muyu_dp_vote_phy_supplies(bool) { std::abort(); }
extern "C" int muyu_dp_vote_aux_clk(bool) { std::abort(); }
extern "C" int muyu_dp_vote_link_clks(bool) { std::abort(); }
extern "C" int muyu_dp_vote_pixel_clk(uint32_t,uint32_t) { std::abort(); }
extern "C" int muyu_qmp_dp_phy_cal_ops(void *ops, void *) {
    static pianodp::FakeDpHardware hardware;
    if (!calibrated) return -1;
    *static_cast<pianodp::QmpDpPhyOps *>(ops) = hardware.makePhyOps();
    return 0;
}

using namespace pianodp;
#ifndef MUYU_PERIPHERAL_PROBE_ONLY
static void failedProbe() {
    level = 3;
    piano_dp_probe();
    assert(!piano_dp_level() && !gDp && !gStarting && !maps && !threads && locks == frees);
    calibrated = true;
    for (unsigned n=1; n<=6; ++n) {
        maps = unmapped = threads = 0;
        denyMap = n;
        piano_dp_probe();
        assert(!piano_dp_level() && !gDp && !gStarting && locks == frees);
        assert(unmapped == n-1 && maps == (n <= 5 ? n : 5));
        assert(threads == (n == 6 ? 1u : 0u));
    }
    denyMap = maps = unmapped = threads = 0;
}

static void testBridge() {
    FakeDpHardware hw;
    hw.setValidDpcd14();
    const uint8_t svds[] = {97, 16, 4};
    hw.setVideoBlock(svds, sizeof svds);
    hw.forceFailRateAboveKhz = 270000;
    PianoDpState state;
    IOLock lock;
    state.lock = &lock;
    ScanoutOps out;
    out.ctx = &state;
    out.start = [](void *s, const DpTiming &m, const DpuPlan &, bool) {
        return dpuStartLocked(static_cast<PianoDpState *>(s), m, 0u, m.hActive * 4u, true);
    };
    out.stop = [](void *s) { dpuStopLocked(static_cast<PianoDpState *>(s)); };
    state.ctrl.configure(3, hw.makeWcdIo(), hw.makeAuxBus(), hw.makePhyOps(), hw.makeVoteOps(), out);
    gDp = &state;
    gDpLevel = 3;
    const PianoDpTiming fhd = toCTiming(default1080p60());
    PianoDpTiming visible[16]{}, active{};
    assert(!piano_dp_is_ready() && !piano_dp_max_pclk_khz());
    assert(!piano_dp_set_mode(&fhd, false) && !piano_dp_dpu_start(&fhd,0,7680,true));
    assert(!piano_dp_get_modes(visible,16) && !claims && !maps);
    const AltModeEvent alt{kDpSvid,0,0,kOriNormal,kMuxDp4Lane,kPinC,1,0,0};
    uint8_t pan[32]{};
    putLe32(pan,board::kPmicGlinkAltModeOwner);
    putLe32(pan+4,kAltModeMsgNotify);
    putLe32(pan+8,(uint32_t(kDpSvid)<<16)|kAltModeOpNotifyInd);
    pan[14]=kMuxDp4Lane;
    pan[20]=0x40|kPinC;
    uint8_t ack[24]{};
    assert(!piano_dp_altmode_receive(pan,20,ack) && !state.dirty);
    pan[12]=1;
    assert(!piano_dp_altmode_receive(pan,sizeof pan,ack) && !state.dirty);
    pan[12]=0;
    assert(piano_dp_altmode_receive(pan,sizeof pan,ack)==sizeof ack && state.dirty);
    assert(le32(ack+12)==kAltModeCmdPanAck && state.pendingAlt.svid==alt.svid);
    assert(state.ctrl.handleAltModeEvent(state.pendingAlt));
    assert(piano_dp_is_ready() && piano_dp_dpu_is_active() && maps == 1 && claims == 1);
    assert(piano_dp_max_pclk_khz() == maxPclkForLink(270000,4));
    assert(piano_dp_get_modes(visible,16) == 2 && piano_dp_get_modes(visible,1) == 1);
    assert(piano_dp_get_active_mode(&active) && active.h_active == 1920);
    assert(piano_dp_find_mode_c(visible,2,&fhd) == 0);
    assert(visible[1].h_active == 1280);
    uint8_t bytes[512]{};
    assert(piano_dp_get_edid(bytes,sizeof bytes)==256 && !memcmp(bytes,hw.edid,256));
    auto changed = fhd;
    changed.h_front_porch++;
    assert(piano_dp_find_mode_c(visible,2,&changed) == -1);
    uint32_t previous[sizeof shadow/sizeof shadow[0]];
    memcpy(previous,shadow,sizeof previous);
    assert(!piano_dp_set_mode(&changed,false));
    assert(!piano_dp_dpu_start(&visible[1],0,5120,true));
    assert(!piano_dp_dpu_start(&fhd,0,7680,false));
    assert(!piano_dp_dpu_flip(0x20000000,7680,3840,2160,false));
    assert(!piano_dp_dpu_flip(0x20000000,64,1920,1080,false));
    assert(!piano_dp_dpu_flip(0xfff00000,7680,1920,1080,false));
    assert(!memcmp(previous,shadow,sizeof previous) && claims == 1 && maps == 1);
    assert(piano_dp_dpu_flip(0x20000000,7680,1920,1080,false));
    assert(shadow[(board::kDpuDma3MdssOff+board::kDpuSsppSrc0Addr)/4] == 0x20000000);
    assert(piano_dp_set_mode(&visible[1],false));
    assert(piano_dp_get_active_mode(&active) && active.h_active == 1280);
    assert(!piano_dp_dpu_start(&fhd,0,7680,true));
    hw.pixelClkFailures = 1;
    assert(!piano_dp_set_mode(&fhd,false));
    assert(piano_dp_get_active_mode(&active) && active.h_active == 1280 && piano_dp_dpu_is_active());
    hw.pixelClkFailures = 2;
    assert(!piano_dp_set_mode(&fhd,false));
    assert(!piano_dp_get_modes(visible,16) && !piano_dp_get_active_mode(&active));
    assert(!piano_dp_is_ready() && !piano_dp_dpu_is_active() && !piano_dp_max_pclk_khz());
    assert(!hw.pixelClkOn && !hw.auxClkOn && !hw.linkClkOn && !hw.wcdSupplyOn);
    assert(!lock.locked);
    gDp = nullptr;
    gDpLevel = 0;
}
#endif

int main() {
    PianoDp service;
    IOService owner;
    SInt32 score = 0;
#ifdef MUYU_PERIPHERAL_PROBE_ONLY
    level = 3; // even an explicit request cannot promote this build
    assert(service.probe(&owner,&score)==&service && service.start(&owner));
    assert(service.registered && service.probeOnly && !service.boardIO);
#else
    level = 0;
    assert(service.probe(&owner,&score)==nullptr);
#endif
    piano_dp_probe();
    uint8_t msg[24]{};
    assert(!piano_dp_level() && !piano_dp_is_active() && !piano_dp_altmode_start(msg));
    assert(!piano_dp_altmode_receive(msg,sizeof msg,msg));
    assert(!locks && !threads && !maps && !claims);
#ifndef MUYU_PERIPHERAL_PROBE_ONLY
    failedProbe();
    testBridge();
    puts("PianoDp C ABI: 7 probe faults, trained clock, EDID modes, preflight, pixel rollback and publication passed");
#else
    puts("PianoDp probe-only: level forced to zero, no maps, workers or pipe claims");
#endif
}
