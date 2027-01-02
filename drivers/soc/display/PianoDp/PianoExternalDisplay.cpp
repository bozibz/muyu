// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8635 (muyu / cliffs) External USB-C DisplayPort IOMobileFramebufferLegacy bridge.
//
// Publishes a second IOMobileFramebufferLegacy service under `/arm-io/dispext0`
// (isMainDisplay() == false) ONLY when booted with `piano-dp=3` (default 0).
// Backed by SM8635 DPU 10.0.1 CTL_1 + DMA3/4 + LM_2/3 + MERGE_3D_2 + INTF_0
// and SMMU stream 0x1c00 (mask 0x02) direct slots 4..6 plus scratch slot 7.
//
// Adapted from BSD-2-Clause-Patent ShengExternalDisplay architecture; see README.md
// for the exact build registration notes required to link into the macOS 27.3 KC.

#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include "PianoDp.h"
#include "PianoDpBoard.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/vm_param.h>
#include <stdint.h>
#include <string.h>

extern "C" {
uint64_t mach_continuous_time(void);

// Existing IOMobileFramebufferLegacy bindings supplied by the macOS 27.3 display support library.
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint64_t native_legacy_surface_allocation(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);

void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_hotplug_notify(void *display, uint64_t state);

OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard);
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors);
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding,
                                   uint32_t range, uint32_t eotf, uint32_t colorimetry,
                                   bool, const OSDictionary *, const OSDictionary *,
                                   const OSDictionary *, const OSSet *);

// Weak board hooks for SMMU slot mapping, UBWC companion lookup, and INTF_0 vblank IRQ.
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
bool native_dpu_ubwc_ready(void) __attribute__((weak_import));
void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical) __attribute__((weak_import));
bool native_dpu_retain_ubwc_companion(uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
                                      uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
                                      uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch) __attribute__((weak_import));

typedef void (*PianoExtVblankCb)(uint64_t absTime, uint64_t contTime, void *ctx);
void piano_ext_vblank_register(PianoExtVblankCb cb, void *ctx) __attribute__((weak_import));

IOService *piano_external_display_allocate(void);
void piano_ext_display_stats(uint32_t out[12]);
}

namespace {

constexpr unsigned kIOAVElementID    = 16;
constexpr unsigned kIOAVElementScore = 24;
constexpr uint64_t kExtColorID       = 200;
constexpr uint64_t kExtTimingBase    = 2000;

constexpr unsigned kExtSmmuSlotBase  = 4;
constexpr unsigned kExtDirectSlots   = 3;
constexpr unsigned kExtScratchSlot   = 7;
constexpr unsigned kExtMaxModes      = 16;
constexpr unsigned kExtMaxPages      = 8192; // 32 MiB in 4 KiB pages

// [0]=conn [1]=w [2]=h [3]=hz [4]=timingId [5]=valOk [6]=valRej [7]=rejReason
// [8]=flips [9]=retires [10]=vsync [11]=hotplugs
static volatile uint32_t gExtStats[12];

inline bool extIsBgra(uint32_t fmt, uint32_t planes) {
    return (fmt == 0x42475241u && planes == 0u) || (fmt == 0x26424741u && planes <= 1u);
}

void cleanDcachePoC(uintptr_t base, uint64_t count) {
    if (!base || !count) return;
#if defined(__aarch64__)
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t step = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 0xfu);
    const uintptr_t start = base & ~(step - 1u);
    const uintptr_t end = base + static_cast<uintptr_t>(count);
    __asm__ volatile("dsb ish" ::: "memory");
    for (uintptr_t a = start; a < end; a += step) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)base;
    (void)count;
#endif
}

__attribute__((noreturn, noinline, used))
void pianoExtGuard(unsigned slot, void *obj, void *caller) {
    panic("PianoExternalDisplay: unimplemented IOMFB slot=%u obj=%p caller=%p conn=%u mode=%ux%u@%u",
          slot, obj, caller, gExtStats[0], gExtStats[1], gExtStats[2], gExtStats[3]);
}

}  // namespace

class PianoExternalDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(PianoExternalDisplay)

    struct DirectSlot {
        OSObject *surface = nullptr;
        IOMemoryDescriptor *memory = nullptr;
        IOMemoryDescriptor *compMemory = nullptr;
        uint32_t iova = 0u;
        uint64_t used = 0u;
        uint64_t anchorPhysical = 0u;
        PianoDpUbwc ubwc{};
    };

    bool logicalPM = false;
    bool connected = false;
    IOPMPowerState pmStates[2]{};

    PianoDpTiming modes[kExtMaxModes]{};
    unsigned modeCount = 0u;
    unsigned activeModeIdx = 0u;
    PianoDpTiming activeMode{};
    uint32_t activeTimingID = static_cast<uint32_t>(kExtTimingBase);
    uint32_t activeWidth = 1920u;
    uint32_t activeHeight = 1080u;
    uint32_t vsyncHz = 60u;
    uint64_t vsyncInterval = 0u;

    IOTimerEventSource *vblankTimer = nullptr;
    IOTimerEventSource *fallbackTimer = nullptr;
    volatile uint64_t hwVblankAbs = 0u;
    volatile uint64_t hwVblankCont = 0u;
    volatile uint32_t hwVblankSeq = 0u;
    uint32_t lastVblankSeq = 0u;
    uint64_t lastVsyncSent = 0u;

    DirectSlot directSlots[kExtDirectSlots]{};
    uint64_t *pageList = nullptr;
    uint64_t directClock = 0u;
    IOBufferMemoryDescriptor *scratchBuf = nullptr;
    uint32_t scratchIova = 0u;
    uint32_t scratchStride = 0u;
    uint32_t scratchBytes = 0u;

    static bool putNumber(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32) {
        OSNumber *n = OSNumber::withNumber(v, bits);
        const bool ok = n && d->setObject(k, n);
        OSSafeReleaseNULL(n);
        return ok;
    }

    static bool putString(OSDictionary *d, const char *k, const char *v) {
        OSString *s = OSString::withCString(v);
        const bool ok = s && d->setObject(k, s);
        OSSafeReleaseNULL(s);
        return ok;
    }

    static void makeExternalUuid(char out[37]) {
        uint8_t uuid[16]{};
        static constexpr char kLabel[] = "piano-external-dp-0";
        uint64_t h = 0xcbf29ce484222325ULL;
        for (unsigned half = 0; half < 2u; ++half) {
            for (const char *c = kLabel; *c; ++c) h = (h ^ static_cast<uint8_t>(*c)) * 0x100000001b3ULL;
            h = (h ^ half) * 0x100000001b3ULL;
            for (unsigned i = 0; i < 8u; ++i) uuid[half * 8u + i] = static_cast<uint8_t>(h >> (8u * i));
        }
        uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0fu) | 0x50u);
        uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3fu) | 0x80u);
        snprintf(out, 37,
                 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                 uuid[0], uuid[1], uuid[2], uuid[3], uuid[4], uuid[5], uuid[6], uuid[7],
                 uuid[8], uuid[9], uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);
    }

    bool ensureScratch(uint32_t w, uint32_t h) {
        if (!w || !h || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state >> 31)) {
            return false;
        }
        const uint32_t stride = (w * 4u + 63u) & ~63u;
        const uint32_t align = (PAGE_SIZE > 16384u) ? static_cast<uint32_t>(PAGE_SIZE) : 16384u;
        const uint64_t bytes64 = (static_cast<uint64_t>(stride) * h + (align - 1u)) &
                                 ~static_cast<uint64_t>(align - 1u);
        if (!bytes64 || bytes64 > static_cast<uint64_t>(kExtMaxPages) * 4096u) return false;
        const uint32_t bytes = static_cast<uint32_t>(bytes64);

        if (scratchBuf && scratchIova && scratchBytes >= bytes) return true;
        if (scratchIova) {
            native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
            scratchIova = 0u;
        }
        OSSafeReleaseNULL(scratchBuf);
        scratchBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, align);
        if (!scratchBuf) return false;
        void *va = scratchBuf->getBytesNoCopy();
        if (!va) { OSSafeReleaseNULL(scratchBuf); return false; }
        bzero(va, bytes);
        cleanDcachePoC(reinterpret_cast<uintptr_t>(va), bytes);

        const unsigned pageCount = bytes / 4096u;
        if (!pageList || pageCount > kExtMaxPages) { OSSafeReleaseNULL(scratchBuf); return false; }
        for (unsigned i = 0; i < pageCount; ++i) {
            IOByteCount segLen = 0;
            const uint64_t pa = scratchBuf->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u,
                                                               &segLen, kIOMemoryMapperNone);
            if (!pa || segLen < 4096u || (pa & 4095u) || pa >= (1ULL << 36)) {
                OSSafeReleaseNULL(scratchBuf);
                return false;
            }
            pageList[i] = pa;
        }
        scratchIova = native_ufs_dpu_map(kExtScratchSlot, pageList, pageCount);
        if (!scratchIova) { OSSafeReleaseNULL(scratchBuf); return false; }
        scratchStride = stride;
        scratchBytes = bytes;
        return true;
    }

    void releaseDirectSlots() {
        for (unsigned k = 0; k < kExtDirectSlots; ++k) {
            DirectSlot &s = directSlots[k];
            if (!s.surface) continue;
            if (&native_dpu_set_scanout_slot) native_dpu_set_scanout_slot(kExtSmmuSlotBase + k, 0u);
            if (&native_ufs_dpu_map) native_ufs_dpu_map(kExtSmmuSlotBase + k, nullptr, 0);
            if (s.compMemory) { s.compMemory->complete(); s.compMemory->release(); }
            if (s.memory) { s.memory->complete(); s.memory->release(); }
            s.surface->release();
            s = {};
        }
    }

    bool publishEdidProperties() {
        PianoDpTiming raw[kExtMaxModes]{};
        const unsigned rawCount = piano_dp_get_modes(raw, kExtMaxModes);
        const uint32_t maxPclk = piano_dp_max_pclk_khz();
        modeCount = 0u;
        for (unsigned i = 0; i < rawCount && modeCount < kExtMaxModes; ++i) {
            const auto &m = raw[i];
            if (m.h_active < 320u || m.v_active < 240u || (m.h_active & 1u) ||
                m.h_active > 3840u || m.v_active > 2160u) continue;
            if (maxPclk && m.pixel_clock_khz > maxPclk) continue;
            if (m.pixel_clock_khz > pianodp::board::kDpMaxPclkKhz) continue;
            modes[modeCount++] = m;
        }
        // The trained link may have fallen back to a lower lane count
        // or symbol clock. Publish the actual selected timing to IOMFB.
        PianoDpTiming selected{};
        if (!maxPclk || !modeCount || !piano_dp_get_active_mode(&selected)) return false;
        const int at = piano_dp_find_mode_c(modes, modeCount, &selected);
        if (at < 0) return false;
        activeModeIdx = static_cast<unsigned>(at);
        activeMode = modes[activeModeIdx];
        activeTimingID = static_cast<uint32_t>(kExtTimingBase + activeModeIdx);
        activeWidth = activeMode.h_active;
        activeHeight = activeMode.v_active;
        vsyncHz = activeMode.refresh_hz ? activeMode.refresh_hz : 60u;
        nanoseconds_to_absolutetime(1000000000ULL / vsyncHz, &vsyncInterval);

        char mfg[4]{}, name[16]{};
        uint16_t prodId = 0u;
        uint8_t wCm = 0u, hCm = 0u;
        piano_dp_get_identity(mfg, &prodId, &wCm, &hCm, name);
        if (!mfg[0]) strlcpy(mfg, "DPX", sizeof(mfg));
        if (!name[0]) strlcpy(name, "External DP", sizeof(name));

        // Use standard 8-bit sRGB colorimetry (1) to avoid macOS 27.3 2-plane b3a8 allocation.
        OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 1, false, nullptr, nullptr, nullptr, nullptr);
        OSArray *colors = OSArray::withCapacity(1);
        OSArray *timings = OSArray::withCapacity(modeCount);
        OSDictionary *attrs = OSDictionary::withCapacity(8);
        OSDictionary *product = OSDictionary::withCapacity(4);
        OSDictionary *transport = OSDictionary::withCapacity(2);

        bool ok = false;
        if (color && colors && timings && attrs && product && transport) {
            auto setElemId = [](OSObject *elem, uint64_t id, uint32_t score) {
                uint8_t *base = reinterpret_cast<uint8_t *>(elem);
                memcpy(base + kIOAVElementID, &id, 8);
                memcpy(base + kIOAVElementScore, &score, 4);
            };
            setElemId(color, kExtColorID, static_cast<uint32_t>(kExtColorID));
            colors->setObject(color);

            for (unsigned i = 0; i < modeCount; ++i) {
                const auto &m = modes[i];
                uint8_t td[80]{};
                auto putW = [&](unsigned off, uint32_t v) { memcpy(td + off, &v, 4); };
                const uint32_t hTotal = static_cast<uint32_t>(m.h_active) + m.h_blank;
                const uint32_t vTotal = static_cast<uint32_t>(m.v_active) + m.v_blank;
                putW(4, hTotal);
                putW(8, m.h_active);
                putW(12, m.h_sync_width);
                putW(20, m.h_front_porch);
                putW(36, vTotal);
                putW(40, m.v_active);
                putW(44, m.v_sync_width);
                putW(52, m.v_front_porch);
                putW(56, (m.refresh_hz ? m.refresh_hz : 60u) << 16);
                putW(68, m.pixel_clock_khz * 1000u);
                if (OSObject *te = native_legacy_ioav_timing(td, 2, 4)) {
                    setElemId(te, kExtTimingBase + i, (i == activeModeIdx) ? 200000u : (100000u - i));
                    native_legacy_ioav_timing_colors(te, colors);
                    timings->setObject(te);
                    te->release();
                }
            }

            putString(product, "ManufacturerID", mfg);
            putNumber(product, "ProductID", prodId);
            putString(product, "ProductName", name);
            attrs->setObject("ProductAttributes", product);
            attrs->setObject("DefaultColorSpaceIsSRGB", kOSBooleanTrue);
            attrs->setObject("SupportsPQEOTF", kOSBooleanFalse);
            putNumber(attrs, "NativeFormatHorizontalPixels", activeWidth);
            putNumber(attrs, "NativeFormatVerticalPixels", activeHeight);
            putString(transport, "Upstream", "DisplayPort");
            putString(transport, "Downstream", "DisplayPort");

            ok = timings->getCount() == modeCount && colors->getCount() == 1u &&
                 setProperty("DisplayAttributes", attrs) &&
                 setProperty("Transport", transport) &&
                 setProperty("ColorElements", colors) &&
                 setProperty("TimingElements", timings);
        }

        OSSafeReleaseNULL(transport);
        OSSafeReleaseNULL(product);
        OSSafeReleaseNULL(attrs);
        OSSafeReleaseNULL(timings);
        OSSafeReleaseNULL(colors);
        OSSafeReleaseNULL(color);
        return ok;
    }

    static void extVblankIsr(uint64_t absT, uint64_t contT, void *ctx) {
        auto *self = static_cast<PianoExternalDisplay *>(ctx);
        if (!self || !self->vblankTimer) return;
        self->hwVblankAbs = absT;
        self->hwVblankCont = contT;
        __atomic_fetch_add(&self->hwVblankSeq, 1u, __ATOMIC_RELEASE);
        self->vblankTimer->setTimeoutUS(1);
    }

    static void vblankFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<PianoExternalDisplay *>(owner);
        const uint32_t seq = __atomic_load_n(&self->hwVblankSeq, __ATOMIC_ACQUIRE);
        if (seq == self->lastVblankSeq) return;
        self->lastVblankSeq = seq;
        if (self->connected) {
            const uint64_t a = self->hwVblankAbs ? self->hwVblankAbs : mach_absolute_time();
            const uint64_t c = self->hwVblankCont ? self->hwVblankCont : mach_continuous_time();
            self->lastVsyncSent = a;
            native_legacy_vsync_notify(self, a, c, self->vsyncInterval);
            __atomic_fetch_add(&gExtStats[10], 1u, __ATOMIC_RELAXED);
        }
    }

    static void dpHotplugCb(bool plug, void *ctx) {
        auto *self = static_cast<PianoExternalDisplay *>(ctx);
        if (!self) return;
        if (IOWorkLoop *loop = self->getWorkLoop()) {
            loop->runAction([](OSObject *owner, void *a0, void *, void *, void *) -> IOReturn {
                static_cast<PianoExternalDisplay *>(owner)->handleHotplug(a0 != nullptr);
                return kIOReturnSuccess;
            }, self, reinterpret_cast<void *>(static_cast<uintptr_t>(plug ? 1u : 0u)));
        }
    }

    void handleHotplug(bool plug) {
        __atomic_fetch_add(&gExtStats[11], 1u, __ATOMIC_RELAXED);
        if (plug) {
            if (connected) return;
            if (!publishEdidProperties()) return;
            installBootDimensions(activeWidth, activeHeight);
            setProperty("DisplayWidth", activeWidth, 32);
            setProperty("DisplayHeight", activeHeight, 32);
            setProperty("DPTimingModeId", activeTimingID, 32);
            native_legacy_set_refresh_properties(this);
            const bool ok = ensureScratch(activeWidth, activeHeight)
                ? piano_dp_dpu_start(&activeMode, scratchIova, scratchStride, true)
                : piano_dp_dpu_start(&activeMode, 0u, activeWidth * 4u, true);
            if (!ok) return;
            connected = true;
            gExtStats[0] = 1u;
            gExtStats[1] = activeWidth;
            gExtStats[2] = activeHeight;
            gExtStats[3] = vsyncHz;
            gExtStats[4] = activeTimingID;
            native_legacy_hotplug_notify(this, 1u);
        } else {
            connected = false;
            gExtStats[0] = 0u;
            if (fallbackTimer) fallbackTimer->cancelTimeout();
            piano_dp_dpu_stop();
            releaseDirectSlots();
            native_legacy_hotplug_notify(this, 0u);
        }
    }

public:
    bool isMainDisplay() override { return false; }

    bool startHardware() override {
        if (piano_dp_level() < 3u) return false;
        nanoseconds_to_absolutetime(1000000000ULL / 60u, &vsyncInterval);
        installBootDimensions(activeWidth, activeHeight);
        if (!installDefaultSurface(activeWidth, activeHeight)) return false;

        char uuidStr[37]{};
        makeExternalUuid(uuidStr);
        setProperty("IOMFBUUID", uuidStr);
        setProperty("external", kOSBooleanTrue);
        setProperty("dt-node", "/arm-io/dispext0");
        native_legacy_hotplug_notify(this, 0u);
        return true;
    }

    bool start(IOService *provider) override {
        if (piano_dp_level() < 3u) return false;
        if (!IOMobileFramebufferLegacy::start(provider)) return false;
        pageList = static_cast<uint64_t *>(IOMallocData(kExtMaxPages * sizeof(uint64_t)));
        if (!pageList) {
            IOMobileFramebufferLegacy::stop(provider);
            return false;
        }
        bzero(pmStates, sizeof(pmStates));
        pmStates[0].version = pmStates[1].version = 1;
        pmStates[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        logicalPM = initialized;
        if (logicalPM) {
            provider->joinPMtree(this);
            if (registerPowerDriver(this, pmStates, 2) == kIOReturnSuccess) {
                changePowerStateToPriv(1);
            }
        }
        if (IOWorkLoop *loop = getWorkLoop()) {
            vblankTimer = IOTimerEventSource::timerEventSource(this, &PianoExternalDisplay::vblankFired);
            if (vblankTimer) loop->addEventSource(vblankTimer);
        }
        if (&piano_ext_vblank_register) piano_ext_vblank_register(&PianoExternalDisplay::extVblankIsr, this);
        piano_dp_set_hotplug_cb(&PianoExternalDisplay::dpHotplugCb, this);
        if (piano_dp_is_ready()) dpHotplugCb(true, this);
        return true;
    }

    void stop(IOService *provider) override {
        if (&piano_ext_vblank_register) piano_ext_vblank_register(nullptr, nullptr);
        piano_dp_set_hotplug_cb(nullptr, nullptr);
        if (IOWorkLoop *loop = getWorkLoop()) {
            if (vblankTimer) { vblankTimer->cancelTimeout(); loop->removeEventSource(vblankTimer); OSSafeReleaseNULL(vblankTimer); }
            if (fallbackTimer) { fallbackTimer->cancelTimeout(); loop->removeEventSource(fallbackTimer); OSSafeReleaseNULL(fallbackTimer); }
        }
        piano_dp_dpu_stop();
        releaseDirectSlots();
        if (logicalPM) { PMstop(); logicalPM = false; }
        IOMobileFramebufferLegacy::stop(provider);
    }

    void free() override {
        releaseDirectSlots();
        if (scratchIova && &native_ufs_dpu_map) {
            native_ufs_dpu_map(kExtScratchSlot, nullptr, 0);
            scratchIova = 0u;
        }
        OSSafeReleaseNULL(scratchBuf);
        if (pageList) {
            IOFreeData(pageList, kExtMaxPages * sizeof(uint64_t));
            pageList = nullptr;
        }
        IOMobileFramebufferLegacy::free();
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *device) override {
        if (!logicalPM) return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
        if (ordinal > 1) return kIOReturnUnsupported;
        if (ordinal == 0) {
            piano_dp_sleep_quiesce();
        } else {
            piano_dp_sleep_wake();
        }
        return IOMobileFramebufferLegacy::setPowerState(ordinal, device);
    }

#define LEAF(n) __attribute__((noreturn, noinline)) void opaque##n() override { pianoExtGuard(n, this, __builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};

OSDefineMetaClassAndStructors(PianoExternalDisplay, IOMobileFramebufferLegacy)

extern "C" {
IOService *piano_external_display_allocate(void) {
    return (piano_dp_level() >= 3u) ? new PianoExternalDisplay : nullptr;
}

void piano_ext_display_stats(uint32_t out[12]) {
    if (!out) return;
    for (unsigned i = 0; i < 12u; ++i) out[i] = gExtStats[i];
}
}
