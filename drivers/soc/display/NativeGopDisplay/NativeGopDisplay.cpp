// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeGopDisplay: macOS 27's display on piano's panel without a display controller driver. An IOMobileFramebufferLegacy
// (IOMobileGraphicsFamily) whose scanout is the linear BGRA framebuffer the firmware left running: ABL's splash region, which
// UEFI's SimpleFbDxe exposes as the GOP and DarwinBoot hands to XNU as the boot console (boot_args Video, PE_state.video). The DPU
// pipeline ABL started keeps scanning that memory at the panel's refresh; this driver only writes it. No display register is touched.
//
// The CPU copy of each swap's main IOSurface into the boot framebuffer, with the family hooks AppleParavirtDisplay (vma2) overrides
// (provenance: UPSTREAM). There is no virtio-gpu scanout and no wait for a virtual GPU's 3D work; the defaults are the panel's.
//
// Since 2026-11-12 the copy is a composition (GopCompose.h, host-tested): layer 0 (the frame)
// with layer 1 (WindowServer's cursor, 'BGRA' premultiplied) blended over it at the layer's origin, and a cursor-only swap redraws only
// the cursor's old and new rectangles. A swap that takes a surface off the screen while the copy thread still reads it completes only
// once that read is done (the family hands the surface back to WindowServer at the completion, and WindowServer draws into it at once:
// the flicker and white bands of 2026-11-11). Flip mode copies while a cursor is on the panel (no cursor pipe yet).
//
// Discovery: IOMobileFramebuffer.framework (iomfb_populate_all_display_infos) counts the DisplayPortCount of the AppleParavirtGPU
// services when an /arm-io node is compatible "paravirtualizedgraphics,gpu", and waits for that many framebuffers. The native ADT has
// such a node (tooling/adt/make-piano-adt.py, configs/k27-gop-display.toml) and this kext provides the nub, AppleParavirtGPU (end of
// this file), so no other display kext is linked natively. probe() takes the nub only on a node marked native-gop-display (that
// opt-in ADT's own node), not with boot-arg native-gop-display=0, and not when an /arm-io/virtio-gpu exists (a virtual machine's
// ADT, where another display driver owns the nub); the refusal strings below still name the VM-era display kext of that case. One
// display is published either way, unless PianoDp's D6 probe is armed (piano-dp=1 with piano-dp-fake=S or piano-dp-fake-boot=1,
// package/PianoDp/DpFake.h): then the nub reports two display ports and a second instance of this
// class, matched by the personality NativeGopDisplayExternal, is a test display backed by a RAM surface, disconnected until its plug
// schedule connects it, that touches no hardware. Without those arguments its probe refuses silently and nothing of it runs.
//
// Every step logs "NativeGopDisplay: ..." (IOLog), so the pstore console mailbox of a headless boot tells how far it got; the second
// display's lines say "NativeGopDisplay-ext: ...".
#include "IOMobileFramebufferABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <MuyuConfig.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/thread_policy.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/device_tree.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "../PianoDpu/PianoDpuFlipClient.h"   // the zero-copy flip's request (native-gop-display-flip=1)
#include "../PianoDpu/DpuModes.h"
#include "../PianoDp/DpFake.h"                 // D6: the second, RAM-backed test display (piano-dp-fake)
#include "GopCompose.h"
#include "GopLayerRoles.h"                        // the composition and the swap pipeline (portable, tests/gop_host.cpp)
#include "GopScale.h"
#include "GopDensity.h"
#include "GopFence.h"
#include "GopPanelPower.h"
#include "../common/PianoBacklightClient.h"
#include "../common/PianoTouchClient.h"
#include "GopRefresh.h"                        // the fixed refresh contract (native-gop-display-120=1; tests/gop_host.cpp)
#include "GopPacing.h"                         // note_vbl_ISR period clamp/guard & async dynamic refresh state machine
#include "GopRelatch.h"                        // pre-row-0 late GPU fence relatch (native-gop-display-relatch=1; tests/gop_host.cpp)
#include "GopLatchSchedule.h"                  // PR #30 (94af491449) HW VBlank PLL anchor & CoarseOvershoot prevention
#include "GopEarlyDone.h"                      // frame arrival/late-frame histogram + opt-in adaptive early_done
#include "SwapChainTimeline.h"                 // 120 Hz triple-buffered swap_wait retirement & VBlank timeline
#include "GopColorLog.h"                       // the Night Shift observer (native-gop-display-color-log=1; tests/gop_host.cpp)
#include "GopBrightnessQueue.h"
#include "GopFrameInfo.h"                      // FrameInfo key enumeration (tests/gop_host.cpp)
#include "GopShot.h"
#include "GopShotDiagnostics.h"
#include "CopyRows.h"
#include <PianoGpuQualificationDisplay.h>
#include <PianoPerfInput.h>
#include "DisplayHold.h"
#if __has_include("MuyuGpuScanoutSync.h")
#include "MuyuGpuScanoutSync.h"
#else
#include "../../../common/include/MuyuGpuScanoutSync.h"
#endif
#if __has_include("GpuFrame.h")
#include "GpuFrame.h"
#else
#include "../../gpu/GpuFrame.h"
#endif
#if __has_include("SurfacePixels.h")
#include "SurfacePixels.h"
#else
#include "../../../common/include/SurfacePixels.h"
#endif
#include "MuyuGpuUbwc.h"
#include "FrameTrace.h"                       // the frame timeline ring (machdep.erhai_trace_display_on, off by default)
static void qualificationDisplay(const PianoGpuQualificationDisplay *evidence) {
    uint32_t enabled=0;
    if(!PE_parse_boot_argn("piano-gpu-r3b",&enabled,sizeof enabled) || enabled!=1)return;
    // MuyuGpu has no qualification-display handler yet. Unsupported calls are harmless.
    IOService *gpu=IOService::copyMatchingService(IOService::serviceMatching("MuyuGpu"));
    if(!gpu)return;
    gpu->callPlatformFunction("piano-gpu-qualification-display",false,const_cast<PianoGpuQualificationDisplay *>(evidence),nullptr,nullptr,nullptr);
    gpu->release();
}

using gopcompose::Job;
using gopcompose::Rect;

extern "C" task_t kernel_task;
extern "C" uint64_t mach_continuous_time(void);

SYSCTL_DECL(_machdep);
static volatile uint32_t gCopyThreads = 4;
static uint64_t gGopDisplaySwaps = 0;
// Resident singleton. No service lookup, allocation or IORegistry access under the swap gate.
static IOService *gThermalListener;
static const OSSymbol *gThermalFrame;
extern "C" void native_gop_thermal_listen(IOService *service)
{
    gThermalFrame = OSSymbol::withCStringNoCopy("muyu-thermal-frame");
    if (gThermalFrame) {
        service->retain();
        __atomic_store_n(&gThermalListener, service, __ATOMIC_RELEASE);
    }
}
extern "C" uint64_t native_gop_display_swaps(void)
{
    return __atomic_load_n(&gGopDisplaySwaps, __ATOMIC_RELAXED);
}
static struct sysctl_oid gCopyThreadsOid;
static bool gCopyThreadsRegistered = false;

static int nativeGopCopyThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value < 1)
        value = 1;
    if (value > 6)
        value = 6;
    __atomic_store_n(&gCopyThreads, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

static void registerNativeGopCopyThreadsSysctl()
{
    if (gCopyThreadsRegistered)
        return;
    bzero(&gCopyThreadsOid, sizeof gCopyThreadsOid);
    gCopyThreadsOid.oid_parent = &sysctl__machdep_children;
    gCopyThreadsOid.oid_number = OID_AUTO;
    gCopyThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gCopyThreadsOid.oid_name = "native_gop_display_copy_threads";
    gCopyThreadsOid.oid_handler = nativeGopCopyThreadsSysctl;
    gCopyThreadsOid.oid_fmt = "I";
    gCopyThreadsOid.oid_descr = "NativeGopDisplay parallel row-copy workers (1..6)";
    gCopyThreadsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = true;
}

static void unregisterNativeGopCopyThreadsSysctl()
{
    if (!gCopyThreadsRegistered)
        return;
    sysctl_unregister_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = false;
}

static bool gFrameTimed = false;   // a frame is under way whose deadline the GPU's clock follows: one at a time, also as the other display takes over

// The panel's frame timeline (FrameTrace.h): swap submitted, programmed with its GPU fence, fence seen by the copy thread, flip call
// and its latch, content counted as shown. The second display (piano-dp-fake) traces into a ring that is never turned on.
static ErhaiTraceRing gDisplayTrace = {0, 16384, 0, nullptr}, gDisplayTraceIdle = {0, 1, 0, nullptr};
static struct sysctl_oid gDisplayTraceOids[2];
static bool gDisplayTraceRegistered = false;
static int displayTraceControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    return erhaiTraceControl(&gDisplayTrace, oid, req);
}
static int displayTraceRead(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return erhaiTraceRead(&gDisplayTrace, req);
}

static uint64_t gHoldWmCalls = 0, gHoldWmNonZero = 0, gHoldWmFail = 0;  // relaxed atomics (primary panel)
static int32_t gHoldWmLastErr = 0;                                       // relaxed atomic (primary panel)

// Every line of an instance names it: "NativeGopDisplay: " (the panel), "NativeGopDisplay-ext: " (D6's second display). A line
// longer than the console's 254 characters goes out in pieces (drivers/common/log/LogLine.h).
#define GOPLOG(fmt, ...) erhai_log::logf(*logTag() ? "NativeGopDisplay-ext: " : "NativeGopDisplay: ", fmt, ##__VA_ARGS__)
#define GOPSTATUS(...) do { if (fStatusLog) GOPLOG(__VA_ARGS__); } while (0)

// NATIVE_GOP_IOMFB_ABI (tooling/k27/build-native-gop-display.sh, from the collection the kernel collection is built from):
// 1 (the default), macOS 27.0.1's vma2 collection, the offsets below; 2, macOS 27.3's mac17j collection (the 27.3 line,
//), whose IOMobileGraphicsFamily is built for a Mac: IOMobileFramebufferLegacy is 9120 bytes (7640 in vma2) and
// IOMFBSwapIORequest 4056 (3400), same vtables. Its offsets follow the #else: each is the one the family's own functions use where
// vma2's use the 27.0.1 offset, instruction for instruction (tooling/k273/diff-field-offsets.py over the 1105 functions of the same
// length in both, every offset unambiguous); the 27.0.1 offsets read from AppleParavirtDisplay's code alone keep their value where
// the family's code shows them unchanged (the swap's rectangles, dirty region, the notify request, the IOAVElement).
#ifndef NATIVE_GOP_IOMFB_ABI
#define NATIVE_GOP_IOMFB_ABI 1
#endif
#if NATIVE_GOP_IOMFB_ABI == 2
// IOMobileFramebufferLegacy (instance 0x23a0)
static constexpr size_t kCurrentSwap = 8192;
static constexpr size_t kSwapQueueFirst = 8200;
static constexpr size_t kSwapQueueLast = 8208;
static constexpr size_t kFenceQueueFirst = kSwapQueueFirst + 16;
static constexpr size_t kDisplayWidth = 8624;
static constexpr size_t kDisplayHeight = 8628;
static constexpr size_t kLastCompletedSwap = 8636;
static constexpr size_t kSystemPowerState = 8652;
static constexpr size_t kAPIPowerState = 8656;
static constexpr size_t kHardwarePowered = 8660;
static constexpr size_t kVsyncClients = 0x2078;
// 27.0.1's kSwapInfoHeld (+7634) is AppleParavirtDisplay's own field in the family's tail padding (no family function touches it,
// and a NativeGopDisplay never writes it: always 0 there); in 27.3's larger instance that place is the family's. Not read: never held.
static constexpr size_t kSwapInfoTime = 264;
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 1144;
static constexpr size_t kSwapID = 1140;
static constexpr size_t kSwapDropReasons = 1164;
static constexpr size_t kSwapInfoA = 1072;
static constexpr size_t kSwapAcceptedTime = 1080;
static constexpr size_t kSwapInfoB = 1136;
static constexpr size_t kSwapMainSurface = 3336;
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
// Disassembly-proven 26C5035r IOMFBSwapIORequest per-layer validation offsets (matches kSwapDirtyValid = 0x228):
static constexpr size_t kSwapUiEdgeMode = 0x214;       // uint32_t[4]: 0=unset, 1=default, >1=non-default UI edge blend
static constexpr size_t kSwapEdrCompBase = 0x22d;      // 9-byte struct[4], byte +8 bit 0 = per-layer EDR compensation
static constexpr size_t kSwapUiSoftEdge = 0x258;       // float[4]: non-zero = soft-edge blend
static constexpr size_t kSwapLayerRotation = 0x268;    // uint32_t[4]: 0=normal, 1..7=rotation/flip
static constexpr size_t kSwapNext = 4040;
static constexpr size_t kSwapPrev = 4048;
// 2026-11-21 (BRIGHTNESS-SLIDER.md): the swap's brightness in the client's record (27.3 IOMobileFramebuffer kern_SwapSetBrightness
// 0x1b5ed92d8 stores 1 at ctx+0x3cc and the nits, a double, at ctx+0x3d6; the record starts at ctx+0x18, as SwapDirtyRegion's
// ctx+0x2f0/+0x344 are the family's rec+0x2d8/+0x32c): flag byte rec+0x3b4, packed double rec+0x3be (s_swap_submit reads rec+0x452).
static constexpr bool kRecBrightnessKnown = true;
static constexpr size_t kRecBrightnessSet = 0x3b4;
static constexpr size_t kRecBrightnessNits = 0x3be;
static constexpr size_t kRecSwapID = 0xd8;
static constexpr size_t kNotifyAsyncReference = 24;
static constexpr size_t kNotifyMask = 120;
static constexpr size_t kNotifyLastTime = 128;
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#else
// macOS 27.0.1's (26A434, the k27 collection's) offsets, each read from AppleParavirtDisplay's code (provenance: UPSTREAM).
// IOMobileFramebufferLegacy (instance 0x1dd8)
static constexpr size_t kCurrentSwap = 6720;       // the swap being programmed
static constexpr size_t kSwapQueueFirst = 6728;    // TAILQ head of the pending swaps
static constexpr size_t kSwapQueueLast = 6736;     // its tqh_last
static constexpr size_t kFenceQueueFirst = kSwapQueueFirst + 16; // TAILQ head of fence-pending swaps
static constexpr size_t kDisplayWidth = 7152;      // display_width() / display_height()
static constexpr size_t kDisplayHeight = 7156;
static constexpr size_t kLastCompletedSwap = 7164; // u32: the swap swap_complete_gated finished last
static constexpr size_t kSystemPowerState = 7180;  // u32: setPowerState's state
static constexpr size_t kAPIPowerState = 7184;     // u32: setAPIPowerState's state
static constexpr size_t kHardwarePowered = 7188;   // u32: the display is powered (swap_wait fails kIOReturnOffline while it is 0)
static constexpr size_t kSwapInfoHeld = 7634;      // u16: swap info notifications are held
static constexpr size_t kSwapInfoTime = 264;       // the swap info's time
// IOMobileFramebuffer (instance 144): set before power management in AppleParavirtDisplay's start_hardware block
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 984;         // bit 0: main surface, bit 1: cursor surface
static constexpr size_t kSwapID = 980;             // u32: the swap's ID
static constexpr size_t kSwapDropReasons = 1004;   // programmed when nothing but bit 3 is set, else dropped
static constexpr size_t kSwapInfoA = 912;          // swap info words 3 and 4
static constexpr size_t kSwapInfoB = 976;
static constexpr size_t kSwapMainSurface = 2944;   // layer i's surface at + 8 * i
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
// The swap's dirty region (added 2026-11-12, read the same way from the family's own code in kc27.bin):
// IOMobileFramebufferLegacy::swap_submit(IOMFBSwapRec *, ...) copies 16 bytes of the client's record (+664) to the request's +417
// (str q0, [x9, #417]) and the low bit of rec +716 to +552; IOMobileFramebufferLegacy::getCurrentDirtyRegion_gated() (0xfffffe00094c8fec)
// returns current swap + 417 when +552 bit 0 is set. The 16 bytes are an IOMFBRect (x, y, width, height; GopCompose.h dirtyRegion).
// The layers' source and destination rectangles beside it: +17 + 16 i and +81 + 16 i. AppleParavirtDisplay::program_hardware_gated hands
// layer 1's surface and destination corner to the host's cursor; a null surface hides it.
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 3384;          // TAILQ entry of the queue
static constexpr size_t kSwapPrev = 3392;
static constexpr bool kRecBrightnessKnown = false;   // the 27.0.1 record's layout was not read
static constexpr size_t kRecBrightnessSet = 0, kRecBrightnessNits = 0;
static constexpr size_t kRecSwapID = 0x98;
// IOMFBNotifyRequest
static constexpr size_t kNotifyAsyncReference = 24;   // OSAsyncReference64 of the user client
static constexpr size_t kNotifyMask = 120;            // which swap info words the client wants; bit 31: as 32-bit halves
static constexpr size_t kNotifyLastTime = 128;        // the time of the previous notification (word 1 is the delta)
// IOAVElement: the element ID and its score
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#endif

static_assert(NATIVE_GOP_IOMFB_ABI == 1 || NATIVE_GOP_IOMFB_ABI == 2, "unknown framebuffer ABI");
static constexpr size_t kFamilyBytes = NATIVE_GOP_IOMFB_ABI == 2 ? 9120 : 7640;
static constexpr size_t kRequestBytes = NATIVE_GOP_IOMFB_ABI == 2 ? 4056 : 3400;
static_assert(kHardwarePowered + sizeof(uint32_t) <= kFamilyBytes, "power field outside framebuffer");
static_assert(kSwapMainSurface + kSwapLayerCount * sizeof(void *) <= kRequestBytes &&
              kSwapPrev + sizeof(void *) <= kRequestBytes, "swap fields outside request");

template <typename T> static T &at(void *base, size_t offset) {return *reinterpret_cast<T *>(static_cast<uint8_t *>(base) + offset);}

// Swap info notifications held (27.0.1: the u16 at kSwapInfoHeld; 27.3: never, see above).
static inline bool swapInfoHeld(void *display)
{
#if NATIVE_GOP_IOMFB_ABI == 2
    (void) display;
    return false;
#else
    return at<uint16_t>(display, kSwapInfoHeld) != 0;
#endif
}

// Kernel interfaces of the collection's kexts with no header here.
void iomfbNoteVBL(IOMobileFramebufferLegacy *, unsigned int periodNs)
    __asm("__ZN25IOMobileFramebufferLegacy12note_vbl_ISREj") __attribute__((weak_import));
void iomfbUpdateSwapInfoState(IOMobileFramebufferLegacy *, IOMFBSwapIORequest *, uint32_t)
    __asm("__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
// 27.3 IOMobileFramebufferLegacy::setDisplayRefreshProperties() (0xfffffe000ac329d0, exported, called by no family code): it calls
// the virtual get_timing_attributes_gated and publishes the six words as the dictionary IOMFBDisplayRefresh (displayMinRefreshInterval,
// ...MachTime, displayMaxRefreshInterval, ...MachTime, displayRefreshStep, ...MachTime); true when published.
bool iomfbSetDisplayRefreshProperties(IOMobileFramebufferLegacy *) __asm("__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv");
void iomfbSwapInfoDispatch(IOMobileFramebufferLegacy *, void *)
    __asm("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
#if NATIVE_GOP_IOMFB_ABI == 2
IOReturn iomfbRelbufInfoDispatch(IOMobileFramebufferLegacy *, uint32_t, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26relbufinfo_notify_dispatchEjyy");
void iomfbSwapNotifyDispatch(IOMobileFramebufferLegacy *, uint64_t, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26swap_notify_dispatch_gatedEyyy");
#endif
IOReturn userClientSendAsyncResult(io_user_reference_t *reference, IOReturn, io_user_reference_t *args, UInt32 count, IOOptionBits)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");   // protected in IOUserClient.h
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
uint32_t ioSurfacePlaneElementWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface20getPlaneElementWidthEj");
uint32_t ioSurfacePlaneElementHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface21getPlaneElementHeightEj");
uint32_t ioSurfaceCompressionTypeOfPlane(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface25getCompressionTypeOfPlaneEj");
bool ioSurfaceProhibitsUseCount(const IOSurface *) __asm("__ZNK9IOSurface17prohibitsUseCountEv");
void ioSurfaceIncrementUseCount(IOSurface *) __asm("__ZN9IOSurface19increment_use_countEv");
void ioSurfaceDecrementUseCount(IOSurface *) __asm("__ZN9IOSurface19decrement_use_countEv");
uint64_t ioSurfaceAllocSize(const IOSurface *) __asm("__ZNK9IOSurface12getAllocSizeEv");

static SurfacePlane ioSurfacePlaneInfo(const IOSurface *surface, uint32_t plane)
{
    return {ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneWidth(surface, plane), ioSurfacePlaneHeight(surface, plane),
            ioSurfacePlaneBytesPerRow(surface, plane), static_cast<uint32_t>(ioSurfacePlaneBytesPerElement(surface, plane)),
            ioSurfacePlaneElementWidth(surface, plane) * ioSurfacePlaneElementHeight(surface, plane),
            ioSurfaceCompressionTypeOfPlane(surface, plane), ioSurfacePlaneCount(surface), ioSurfaceAllocSize(surface)};
}

static SurfacePixels planePixels(const IOSurface *surface, uint32_t plane)
{
    return surfacePixels(ioSurfacePlaneInfo(surface, plane));
}

static bool isSurfacePixelsCompressed(const IOSurface *surface)
{
    return surface && ioSurfacePixelFormat(surface) == gopcompose::kFormatBGRALossless &&
           ioSurfacePlaneCount(surface) == 1 && planePixels(surface, 0).flagsBytesPerRow != 0;
}
// A cursor surface's glyph rectangle (x, y, width, height) and hot spot (x, y) as six words, returned through x8: AppleParavirtDisplay
// zeroes 24 bytes and reads them so (program_hardware_cursor_gated +0xb8..+0x110). GopCompose.h's glyphRect checks them.
struct IOSurfaceOriginAndExtents {
    uint32_t words[6];
};
IOSurfaceOriginAndExtents ioSurfaceOriginAndExtents(IOSurface *) __asm("__ZN9IOSurface24getImageOriginAndExtentsEv");
// IOAVVideoTimingData: per axis (horizontal, vertical) 32 bytes of which total +4, active +8, sync width +12, back porch +16,
// front porch +20, sync rate +24, sync polarity +28, then the pixel clock at +68.
OSObject *ioavTimingWithData(const void *data, uint32_t standardType, uint32_t timingStandard)
    __asm("__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard");
void ioavTimingSetColorElements(OSObject *, OSArray *) __asm("__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray");
OSObject *ioavColorWithCapabilities(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf,
                                    uint32_t colorimetry, bool, const OSDictionary *, const OSDictionary *, const OSDictionary *,
                                    const OSSet *)
    __asm("__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange"
          "18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet");

extern "C" void thread_set_thread_name(thread_t thread, const char *name);
extern "C" kern_return_t thread_policy_set(thread_t thread, thread_policy_flavor_t flavor, thread_policy_t policy_info,
                                           mach_msg_type_number_t count);

class NativeGopDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeGopDisplay)
public:
    IOService *probe(IOService *, SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool start_hardware() override;
    IOReturn stop_hardware_gated() override;
    IOReturn swap_begin_gated() override;
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn swap_start(unsigned int *, IOUserClient *) override;
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *) override;
    IOReturn verify_swap(IOMFBSwapIORequest *) override;
    IOReturn swap_layer_map(IOMFBSwapIORequest *, unsigned int) override;
    IOReturn surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) override;
    IOReturn surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) override;
    IOReturn set_display_device(unsigned int) override;
    IOReturn set_digital_out_mode(unsigned int, unsigned int) override;
    IOReturn get_block_size(task *, unsigned int, unsigned int *) override;
    IOReturn get_block(task *, unsigned int, unsigned int, unsigned long long const *, unsigned int, unsigned char *,
                       unsigned long) const override;
    IOReturn get_dot_pitch(unsigned int *) override;
    IOReturn get_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_color_remap_mode(DisplayColorRemapMode) override;
    IOReturn get_color_remap_mode(DisplayColorRemapMode *) const override;
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) override;
    IOReturn set_matrix(unsigned int, unsigned long long const (*)[3][3]) override;   // slot 309: Night Shift (GopColorLog.h)
    IOReturn setBrightnessCorrection(unsigned int) override;                            // slot 314: its brightness correction
    IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
    IOReturn supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
    bool finfo_support_io_shared_queue() override;
    IOReturn factory_portal(void *, task *) override;
    IOReturn executeFactoryConfigurations_gated() override;
    IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) override;
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *) override;
    IOReturn notify_swap_done_gated(unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
    IOReturn notify_crc_ready_gated(unsigned int) override;
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *, IOMFBSwapCompletionState) override;
    bool are_timings_enabled() const override;
    // Advertise 0 (no Apple DCP hardware content protection) so QuartzCore/WindowServer do not allocate
    // CPU-unmappable protected IOSurfaces. Adapted from GopFramebuffer PR #18 (53f49cd, BSD-2-Clause-Patent).
    uint32_t protection_bits() override;
    using IOMobileFramebufferLegacy::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOReturn do_power_state_change_gated() override;
    IOReturn get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) const override;

private:
    // The timing published (ADT refresh-hz, boot-arg native-gop-display-hz, 30 to 240; default 60), or the active M3 mode.
    uint32_t fRefreshHz;
    // native-gop-display-120=1 (default 0; GopRefresh.h): the panel's own 120 Hz told
    // through every interface WindowServer reads: the timing element at fRefreshHz (120 unless native-gop-display-hz says otherwise),
    // get_timing_attributes_gated at one fRefreshHz period (the family's answers 1/60 s whatever the mode), IOMFBDisplayRefresh published
    // from it before the service registers, and the VBL tick on absolute deadlines. Off: the family's slot and the relative tick, as before.
    bool fRefreshContract = false;
    bool fNoteVblWanted = true;
    goprefresh::HwScaleMode fHwScaleMode = goprefresh::HwScaleMode::kScale4x;
    uint32_t fVrrMinHz = 0;         // native-gop-display-vrr-min-hz (0 = fixed rate)
    bool fExplicitFalse = false;    // native-gop-display-explicit-false=1 (explicit false multi-plane/cursor keys when MaxNumLayers==1)
    bool fFrameInfoEnabled = true;
    unsigned fDpuModeHz = 0;
    bool fAllowMultiModes = true;   // native-gop-display-modes=0 restores single-timing mode
    bool fAllow144Hz = false;       // native-gop-display-144=1 opts into 144 Hz pending live MM0 bw verification
    bool fDynRefresh = false;       // non-blocking async refresh transitions off IOMFB WorkLoop
    bool fModeSwitchLocked = false;
    goprefresh::PanelModeTable fModeTable{};
    volatile uint32_t fModeSwitchGen = 0; // bumped on each committed refresh switch to force full re-commit
    uint32_t fSeenModeSwitchGen = 0;      // copy thread: last fModeSwitchGen re-committed
    IOLock *fDpuSwitchLock = nullptr;
    thread_call_t fDpuRefreshCall = nullptr;
    IOCommandGate *fDpuRefreshGate = nullptr;
    IOCommandGate *fDpuGateRef = nullptr;   // retained for off-workloop thread_call dispatch under fDpuSwitchLock
    goppacing::AsyncRefreshState fAsyncRefresh = {};
    volatile uint32_t fActiveRefreshHzAtomic = 60u;
    volatile bool fDpuStopping = false;
    uint64_t fPrevVblTs = 0;
    uint32_t fNoteVblCalls = 0;
    IOReturn setPianoDpuMode(unsigned hz, unsigned &verifiedHz);
    void setRefresh_gated(uint32_t hz, uint32_t timingID);
    IOReturn selectMode_gated(unsigned int colorID, unsigned int timingID);
    IOReturn publishMode_gated(unsigned int colorID, unsigned int timingID);
    static int refreshHzSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    goppacing::AsyncRefreshState::EnqueueResult enqueueDynamicRefresh(uint32_t targetHz, bool *kicked = nullptr);
    static void dpuRefreshWorker(thread_call_param_t, thread_call_param_t);
    static IOReturn applyActiveRefreshGated(OSObject *owner, void *arg0, void *, void *, void *);
    void emitNoteVbl_gated();
    mutable uint32_t fTimingAttributeCalls = 0;
    // The panel's physical size (ADT panel-width-mm / panel-height-mm, boot-arg native-gop-display-mm=WIDTHxHEIGHT; default piano's
    // 239x163 mm, about 340 dpi at 3200x2136). macOS offers its HiDPI ("looks like" half the pixels) modes by the density these give.
    uint32_t fWidthMM, fHeightMM;
    static constexpr uint32_t kColorID = 100, kColorHdrID = 101, kTimingID = 1000;  // AppleParavirtDisplay's IDs of its first color and timing element
    uint32_t fTimingID = kTimingID; // active TimingElement ID (1000 = 120 Hz default)
    bool fHdrEnabled = false, fHdrColorActive = false, fRgb10Dirty = false;
    uint32_t fHdrMode = 0;

    bool readFramebuffer();
    bool clean_queue_gated();
    void program_hardware_gated();
    struct FrameStats;
    void sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width, uint64_t height,
                   FrameStats &stats, bool thumb);
    void logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh);
    void copyLoop();
    static void copyThreadMain(void *, wait_result_t);
    void fenceLoop();
    static void fenceThreadMain(void *, wait_result_t);
    void resolveJobFences(Job &job, bool *answered, bool *retired, bool *covered,
                          uint32_t *tracedFence, bool *tracedFenced, bool onFenceThread,
                          bool *powerAborted = nullptr);
    struct BandJob;
    struct Band;
    struct PoolWorker;
    static void poolWorkerMain(void *, wait_result_t);
    void poolWorkerLoop(PoolWorker *);
    void startPool();
    void stopPool();
    void composeBand(Band *, uint32_t *scratchLine, uint8_t *scratchRow, uint32_t *scratchOverlay);
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *, bool *cached);
    void releaseSurfaceMaps();
    void stopCopies();
    // The composition (GopCompose.h): the jobs the swaps and the refresh ticks hand the copy thread, what it draws.
    struct Mapped {                   // a surface opened for one job
        IOMemoryDescriptor *memory;   // prepared while its map is kept (SurfaceMap)
        bool cached;
    };
    bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
    bool ensureBuffers();
    uint64_t fHardwareScaleRefusals = 0, fHardwareScaledFrames = 0;
    void runJob(const Job &, bool retired, bool covered, bool *flipped, bool *holdSlot = nullptr,
                bool *latchedOut = nullptr, bool *fullCopiedOut = nullptr,
                bool *baseFlipLatchedOut = nullptr, bool *bootBackedOut = nullptr);
    struct Pointer {                             // layer 1 as one job shows it
        gopcompose::Overlay overlay{};
        Rect onPanel{};
        IOSurface *surface = nullptr;
        IOBufferMemoryDescriptor *scaled = nullptr;   // drawn from here instead, plain rows of kPointerMax pixels
    };
    static constexpr uint32_t kPointerMax = 512;      // matches pianodpu::cursor::kMaxDim
    static constexpr unsigned kPointerBuffers = 3;    // one on the panel, one a late flip may still put there, one to write
    IOBufferMemoryDescriptor *fPointers[kPointerBuffers] = {};   // copy thread
    unsigned fPointerNext = 0;
    gopscale::ScaledPointerCache fPointerCache{};                // copy thread: caches scaled HiDPI cursor bitmap
    uint32_t *fPointerScratch = nullptr;                         // copy thread: reusable row scratch for scaleGlyph
    uint64_t fPointerScratchBytes = 0;
    Pointer pointerOf(const Job &);
    void scalePointer(Pointer &, const gopcompose::BaseGeometry &, bool overlayChanged);
    bool compose(const gopcompose::Plan &, const Job &, IOSurface *base, const Pointer &, bool *copied);
    void auditDamage(const gopcompose::Plan &, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow);
    void queueRefresh(const Job &);
    static void retainJob(const Job &);
    static void releaseJob(const Job &);
    void noteLayers(const gopcompose::SwapLayers &, uint32_t swapID);
    static void jobDoneAction(OSObject *, IOInterruptEventSource *, int);
    bool completeInFlight();
    bool createDisplayAttributes();
    void drawBars();
    static void vblFired(OSObject *, IOTimerEventSource *);

    struct SwapInfo {   // IOMobileFramebufferLegacy::SwapInfoBlob as AppleParavirtDisplay fills it (48 bytes)
        uint32_t swapID;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing = 6;

    PE_Video fVideo;
    uint64_t fVideoPhys;
    IOMemoryMap *fScanoutMap;
    uint8_t *fScanout;
    bool fShotEnabled, fShotRegistered, fShotDiagnostics;
    uint64_t fShotEpoch;   // odd during a copy-thread presentation, even when idle
    gopshot::BusyCounts fShotBusy;
    struct sysctl_oid fShotOid;
    void registerShot();
    void holdFrame(bool hold);
    static int shotSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int shotRead(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t, uint32_t, uint32_t);
    gopcompose::Tables *fTables;   // the 'RGhA' and 'b3a8' conversions, made with the row buffers
    uint8_t *fRow;            // one source row ('RGhA': 8 bytes a pixel)
    uint32_t *fLine;          // one composed row, written to the scanout at once (it is write-combined)
    uint32_t *fOverlayRow;    // the cursor's part of a row
    uint64_t fRowBytes;
    IOTimerEventSource *fVBL;
    DisplayColorRemapMode fColorRemapMode;
    uint32_t fSurfaceFormat;
    bool fDisplayOn;
    uint64_t fFrames;
    // Each new combination of layers, and each new kind of layer (its index, size and format, or off), logged once.
    struct LayerKind {
        uint32_t layer, width, height, format;
        bool off;
    };
    static constexpr unsigned kLayerKinds = 32;
    LayerKind fKinds[kLayerKinds];
    unsigned fKindCount;
    uint32_t fMasksSeen;
    // What the last new frame copied to the panel looked like, from every 4th pixel of every 4th row of the copied (BGRA) rows, in any
    // source format: the share of non-black pixels in per mille, the mean colour and the centre pixel (0xRRGGBB).
    struct FrameStats {
        uint64_t samples, lit, raw, red, green, blue;
        uint32_t centre;
    };
    // Shared across all bands of one compose() call (lives on compose()'s stack, which outlives the pool round).
    struct BandJob {
        const gopcompose::RowSource *base = nullptr;
        const gopcompose::RowSource *cursor = nullptr;
        bool haveBase = false, haveCursor = false, baseCached = false, cursorCached = false;
        const gopcompose::Overlay *overlay = nullptr;
        const Rect *onPanel = nullptr;
        const Job *job = nullptr;
    };
    struct Band {
        const BandJob *shared = nullptr;
        Rect rect{};
        uint64_t invalidateNs = 0, readNs = 0, convertNs = 0, writeNs = 0;
        bool aborted = false;
    };
    static constexpr unsigned kPoolHelpers = 5;   // up to 6 concurrent workers (copy thread + 5 persistent helpers)
    static constexpr int32_t kParallelMinRows = 128;
    struct PoolWorker {
        NativeGopDisplay *owner = nullptr;
        unsigned index = 0;
        uint32_t *line = nullptr;
        uint8_t *row = nullptr;
        uint32_t *overlay = nullptr;
        bool started = false;
        bool done = false;
    };
    IOLock *fPoolLock = nullptr;
    uint64_t fPoolGen = 0;
    uint32_t fPoolPending = 0;
    uint32_t fPoolActiveCount = 0;
    unsigned fPoolHelperCount = 0;
    bool fPoolStop = false;
    PoolWorker fPoolWorkers[kPoolHelpers]{};
    Band *fPoolBands[kPoolHelpers]{};
    uint64_t fLastLitPerMille, fLastMean, fLastCenter;
    // The boot-time timeline: the uptime of WindowServer's first frame and of the first frame copied
    // at least half lit (the login window), each logged once with its uptime in ms.
    uint64_t fFirstFrameMs = 0;
    bool fFirstLitLogged = false;
    // The thumbnail (boot-arg native-gop-display-thumb=SECONDS, default 30, 0 off): a coarse picture of a frame as copied, logged on the
    // first frame and then every period, so a run without a camera shows what the panel showed. kThumbCols x kThumbRows cells, each the
    // mean luminance of its samples, as one of kThumbRamp's characters.
    static constexpr unsigned kThumbCols = 80, kThumbRows = 27, kSampleStep = 4;
    uint32_t fThumbPeriod;
    uint32_t fThumbLimit, fThumbsTaken;   // boot-arg native-gop-display-thumbs=N: at most N a boot (default 3, 0: no limit)
    uint64_t fThumbNext;              // mach time the next thumbnail is due (0: on the next new frame)
    volatile bool fThumbRequested;    // a refresh copy was asked for to take it (a static screen has no new frames)
    uint32_t *fThumbLuma, *fThumbCount;
    uint64_t fTicks, fDropped, fReported;
    uint64_t fWaitFailures, fWaitReleased, fWaitTimeouts;
    uint64_t fCopies, fCopyNs, fCopyMaxNs, fReadNs, fConvertNs, fWriteNs, fPrepareNs;
    // The family's queue after each swap_begin_gated (a VBL tick, a submission, a deferred completion; GopCompose.h queueTick):
    // fStalled ("ticks stalled"), a swap queued while none is current, which nothing in progress will program (0 expected, as in every
    // log before 2026-11-12); fBehind (per period), a swap queued behind one that waits for its copy (native-gop-display-defer's
    // back-pressure: WindowServer swapping faster than the copies go). Until 2026-11-12 one counter was both: with the deferred
    // completions it climbed in every animation and looked like a stall (queue6's images, 114-400 a boot).
    uint64_t fSubmitted, fStalled, fBehind;
    uint64_t fSubmitTime[16], fFenceWaits, fFenceWaitNs, fFenceWaitMaxNs;   // swap submitted -> programmed (IOSurface fences)
    ErhaiTraceRing *fTrace = &gDisplayTraceIdle;   // gDisplayTrace for the panel
    uint64_t fLastFrameTime, fSecondStart, fSecondFrames, fPeakFps;
    uint64_t fCopyRequestTime, fWakeMaxNs, fWakeLate, fVBLDue, fVBLLateMaxNs, fVBLLate;
    // The kernel mappings of the last surfaces copied (WindowServer swaps a few framebuffers in turn). Since 2026-11-12 a surface's
    // memory is prepared once, when it is mapped, and completed when its map is dropped (it was prepared and completed around every
    // job: the ~300 us "prepare" of each copy, which would be most of a small damage copy's cost).
    struct SurfaceMap {
        IOSurface *surface;   // retained while mapped
        IOMemoryMap *map;
        uint64_t used;
    };
    static void dropSurfaceMap(SurfaceMap &);
    static constexpr unsigned kSurfaceMaps = 8;   // the frames and the cursor's images
    SurfaceMap fSurfaceMaps[kSurfaceMaps];
    uint64_t fSurfaceMapClock;
    // The copies run on a thread of their own, so the command gate WindowServer swaps through is never held for a copy. The thread
    // draws the newest state asked for (GopCompose.h's slot: the jobs it had no time for are merged into the next). A swap completes
    // at once, unless the copy thread is reading a surface the swap takes off the screen (native-gop-display-defer, default 1): then
    // once that read is done, from the work loop (fJobDone). Flip mode: once the swap's own job is done.
    IOLock *fCopyLock;
    gopcompose::Slot fSlot;           // fCopyLock: the waiting job (its base and overlay retained)
    gopcompose::Busy fFenceBusy;      // fCopyLock: Stage 1 (fenceLoop) job currently waiting on GPU fences
    gopcompose::ReadySlot fReadySlot; // fCopyLock: Stage 1 -> Stage 2 handoff (fence-retired job ready for DPU/compose)
    gopcompose::Busy fBusy;           // fCopyLock: Stage 2 (copyLoop) job currently drawing/flipping/latching
    uint64_t fDoneSerial;             // fCopyLock: the last job done
    uint64_t fCursorSerial = 0;       // fCopyLock: the newest swap whose cursor latched asynchronously (erhai PR #571)
    uint64_t fWaitSerial;             // fCopyLock: the job the waiting swap needs done (0: none waits)
    gopcompose::BootBackRetry fBootBackRetry; // fCopyLock: bounded retry when dpuFlip(nullptr) fails on a live flipped surface
    volatile uint8_t fBootBackRetryActive = 0; // lock-free mirror of fBootBackRetry.active for swap_begin_gated()
    bool fBootBackRetryDue = false;   // fCopyLock: VBL tick or wake authorized one retry attempt
    bool fCopyStop, fCopyThreadDone;
    bool fPipeline2Stage = false;     // native-gop-display-pipeline=1: 2-stage fenceLoop + copyLoop pipelining
    bool fFenceThreadDone = true;     // fCopyLock: true when fenceLoop is not running or has exited
    bool fPendingCursorOvertake = false; // fCopyLock: fenceLoop asked Stage 2 to push an async standalone cursor flip
    volatile uint32_t fFenceAbortForPower = 0; // atomic: 1 while power-off or shutdown requests immediate fence-wait abort
    volatile uintptr_t fActiveFenceWakeChannel = 0; // atomic: event_t wait channel active inside waitGpuFence()
    uint64_t fCopiesSkipped;
    gopcompose::Pipeline fPipe;       // the work loop's: the layers (their surfaces retained), the refresh countdown
    gopcompose::PanelState fPanel;    // the copy thread's: what the panel shows
    uint32_t fDefer;                  // gopcompose::DeferMode
    uint32_t fRefreshPolicy;          // gopcompose::RefreshPolicy (native-gop-display-refresh)
    pianoperf::InputNotifier fPointerInput;
    uint32_t fCursorMode;             // native-gop-display-cursor: 0 layer 1 not drawn, 1 its glyph rectangle, 2 the whole surface
    IOInterruptEventSource *fJobDone; // the copy thread -> the work loop: the job a swap waits for is done
    using InFlightQueue = gopcompose::InFlight<IOMFBSwapIORequest, 16>;
    InFlightQueue *fInFlight = nullptr; // heap-allocated (keeps sizeof(NativeGopDisplay) <= 16 KiB)
    uint32_t fInFlightCount = 0;      // fInFlight's count, read off the work loop
    volatile bool fLastFlipped;       // the job the swap waited for was flipped (flip mode)
    uint64_t fLastBaseFlipLatchedSerial = 0;  // fCopyLock: baseSerial of newest non-cursorOnlyReuse base flip latched on DPU
    uint64_t fLastBootBackSerial = 0;         // fCopyLock: job serial that latched back to boot FB
    bool fFrameCovered;               // copy thread: the last frame's copy waited for its fence and saw it retired
    bool fNeedFenced;                 // copy thread: the fence the panel's state needs (the newest swap job's), when it has one
    uint32_t fNeedFence;
    volatile bool fUnfinished;        // copy thread -> work loop: a swap's job was left undrawn (its fence had not passed): retry
    volatile uint64_t fAbortSerial;   // work loop -> copy thread: the refresh with this serial stops at its next row
    uint64_t fUnfinishedJobs, fRetries, fRefreshAborts;
    uint64_t fDeferred, fDeferNs, fDeferMaxNs;
    uint64_t fCursorJobs, fCursorNs, fCursorMaxNs, fCursorForced;
    int32_t fCursorX, fCursorY;       // copy thread: where the cursor was drawn last (its layer origin)
    uint32_t fCursorLogs;
    uint32_t fGlyphW, fGlyphH;        // copy thread: the cursor surface's size last logged
    Rect fGlyphLogged;
    // The GPU's fence rule (PianoA830): WindowServer swaps a frame when its command buffer is scheduled, not when
    // the GPU finished it, and the family's IOSurface fences do not see the A830's work. So a swap records the newest fence the GPU
    // had handed out when it was programmed, and its worker first waits until the GPU retired that fence.
    // PianoA830's registered service is found by class and asked with callPlatformFunction("native-adreno-fences"),
    // so neither kext links against the other; without it, or with boot-arg native-gop-display-gpu-fence=0, nothing waits.
    // Since 2026-11-12 a frame the GPU has not finished is never copied (50 ms before, then copied anyway: the login's white bands):
    // native-gop-display-gpu-fence-ms (default 2000, 10..10000) is the hang guard; it stays longer than PianoA830's hangcheck
    // watchdog (Linux erhai-v1.0.2 msm_ringbuffer.h:94 max 1000 ms + recovery, cf. drm_atomic_helper.c:1840-1865,1965 10*HZ)
    // so GPU recovery fires first. A job whose wait hits it is counted, reported to PianoA830's fault path, left undrawn, and
    // retried on the next ticks until the GPU retired the fence.
    uint32_t fGpuFenceWaitMs;
    bool fGpuFences;
    IOService *fGpu;                  // retained once found (written once, by the swap path)
    const OSSymbol *fGpuFenceSymbol;
    uint64_t fGpuLookupNext;          // mach time of the next lookup while none was found
    bool fGpuFenceIrq = false;
    bool fGpuWaitLog = false;
    struct GpuWaitTiming {
        uint64_t waits = 0, waitNs = 0, maxNs = 0, timeouts = 0;
        uint64_t irqChanges = 0, timerWakes = 0, holds = 0, holdNs = 0;
    } fGpuTiming;  // protected by fCopyLock
    uint64_t fUnfinishedTotal = 0;
    uint32_t fGpuFencePollMode = gopfence::Unavailable;  // atomic, sampled once per wait
    struct sysctl_oid fGpuFencePollOid = {};
    struct FencePollTiming {
        uint64_t waits = 0, sleeps = 0, sleepNs = 0, lateSleeps = 0;
    } fFencePollTiming[2];  // legacy and deadline statistics, under fCopyLock
    // The display power for other drivers: every power change call publishes "piano-display-power" (boolean),
    // and a change of it is messaged to the interested clients (kIOMessageServicePropertyChange, the property's name), always.
    // The backlight callout (boot-arg piano-backlight=2 only; without it nothing more runs): each call is then also handed to
    // PianoBacklight (package/PianoBacklight/PianoBacklightClient.h), found by class like the GPU.
    bool fBacklightCallout;
    IOService *backlightService();
    IOService *fBacklight;            // retained once found
    gopcompose::DisplayPowerPublishState fPowerPublish;   // what "piano-display-power" was last messaged as
    gopcompose::PanelPower fPanelPower;        // under fCopyLock
    uint32_t fPanelSystem, fPanelAPI;          // under fCopyLock: raw states for the backlight
    bool fPanelWantsTouch, fPanelNeedsWake, fPanelBacklightOnly;
    IOService *fPanelTouch;                   // the copy thread's reference for the active touch hold
    // The VBL tick while the display is off (2026-11-12 "Idle wakeups by driver"): it stops once nothing is queued,
    // waiting, refreshed or retried (a submitted swap calls swap_begin_gated anyway, the display's power-on starts it again), instead of
    // 60 wakeups a second for nothing. native-gop-display-vbl=0: the tick runs always, as before.
    bool fVblDarkStop, fVblStopped;
    uint32_t fVblStops;
    // native-gop-display-vbl=2 (the default with damage copies, 2026-11-12): the tick also stops while the display is on and nothing
    // moves (GopCompose.h vblIdleStops); a submitted swap, a deferred completion and the power-on call swap_begin_gated anyway.
    bool fVblIdleStop, fVblIdle;
    unsigned fVblMode = 0;
    int32_t fVblIdleStopOverride = -1;     // -1: unset (fFlipMode || fVblIdleStop), 0: forced off, 1: forced on
    uint32_t fVblZeroClientMode = 0;       // native-gop-display-vbl-zero-client (default 0)
    goprefresh::VblZeroClientGate fVblClientGate{};
    goprefresh::VblIdleHysteresis fVblIdleHysteresis{};
    uint32_t fVblSourceLast = 0;
    uint32_t fVblVsyncClientsLast = 0;
    uint32_t fVblHwLiveLast = 0;
    uint32_t fVblGraceLeftLast = 0;
    uint64_t fVblSwFiresTotal = 0;
    uint64_t fVblHwFiresTotal = 0;
    uint64_t fVblIdleStopsTotal = 0;
    uint64_t fVblDarkStopsTotal = 0;
    bool fVblSysctlsRegistered = false;
    static int vblIdleStopSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int vblZeroClientSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int vblStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int verifySwapStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    uint64_t fIdleStops, fTickRuns, fReportNext, fReportStart;
    uint32_t fStatusLog;
    uint64_t fPresented = 0, fPresentedContent = 0, fPresentedFlips = 0, fPresentedCopies = 0;
    uint64_t fFramePropIntervalAbs = 0;
    uint64_t fFramesSelectedPublished = 0, fFramesSelectedPublishedAbs = 0;
    uint64_t fPresentedPublished = 0, fFramesShownPublishedAbs = 0;
    // Damage copies (native-gop-display-damage, default 1, 2026-11-12): a new frame whose
    // swap carries a dirty region (kSwapDirtyRegion) and whose GPU work was fence-covered recomposes only that region and the cursor's
    // rectangles, not 27 MB. After each such frame kAuditPoints panel pixels outside the region are compared with the new frame; one
    // that differs turns damage off for the boot and composes the whole panel at once. The whole panel is composed again at least every
    // native-gop-display-damage-full seconds (default 10, 0 never) while frames come. 0: every frame whole, the tick as before
    // (native-gop-display-vbl=1): the behaviour before 2026-11-12's damage copies.
    uint32_t fDamageMode, fDamageFullS;
    bool fDamageAuditOff;
    uint32_t fAuditState, fDirtyLogs;
    uint64_t fLastFullCompose;
    uint64_t fDirtyFrames, fPeriodFrames, fDirtyFramesAll;   // new frames whose swap named a region / new frames (this period), named (boot)
    uint64_t fDamageCopies, fDamageNs, fDamageMaxNs, fDamagePixels, fDamageNothing, fDamageRefreshes;
    uint64_t fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther;
    uint64_t fAuditSamples, fAuditMismatches;
    bool fAuditFailedNow;                     // copy thread: the job's audit found a pixel the region did not name
    gopcompose::SwapSequence fSequence;       // the swaps programmed, by number: a gap makes the next frame whole
    uint64_t fSwapGaps, fShapeChanges;
    uint64_t fLastShape;                      // the last frame's surface: width, height, format, row bytes (another one: whole)
    int32_t fAuditX, fAuditY;
    uint32_t fAuditShown, fAuditWanted, fAuditBad, fAuditCount;
    void publishDisplayPower(bool on);
    void backlightCallout(bool on);
    bool setPanelPower(bool on, uintptr_t system, uintptr_t api);
    void swapBrightness(const uint8_t *rec);   // 2026-11-21: lockless capture of the swap's nits (27.3 verified 0x3b4/0x3be)
    void drainSwapBrightness();                // work-loop drain to PianoBacklight (no IORegistry/callout on swap_submit)
    gopbrightness::Queue fSwapBrightnessQueue;
    uint32_t fSwapNitsRejected = 0;
    int32_t fSwapNitsLast = -1;
    uint32_t fSwapNitsSent = 0;
    gopearly::State *fEarlyDone = nullptr;   // points to gEarlyDone for !fExternal (keeps sizeof(NativeGopDisplay) <= 16 KiB)
    bool fEarlyScreenHeld = false;
    bool fInVblTick = false;
    uint32_t fEarlyHoldMs = gopearly::kDefaultHoldMs;
    // Zero-copy flips (boot-arg native-gop-display-flip=1, with PianoDpu's piano-dpu=2 piano-dpu-flip=4;
    // without the argument nothing of this runs): the copy thread hands a swap's surface, after the GPU fence wait, to PianoDpu's
    // "PianoDpuFlip" (package/PianoDpu/PianoDpuFlipClient.h), found by class like the GPU; refused, it copies the surface as before
    // and asks for the boot framebuffer back. The swap completes only then (native-gop-display-defer=2: on the work loop, fJobDone):
    // the surface it replaces is free once the new one latched. A flipped swap needs no refresh copies (the DPU reads the surface every
    // frame), and the VBL timer runs only while refresh copies or a stalled queue need it. The DPU has no cursor pipe yet: while a
    // cursor is on the panel every frame is composed into the boot framebuffer (and that put back), flips resume once it hides.
    bool fFlipMode;
    // native-gop-display-builtin=1 (default 0): the panel published as a built-in display ("external" false, as a Mac's internal
    // panel), so System Settings and CGDisplayIsBuiltin call it built-in. Off by default: WindowServer treats a built-in display
    // differently (CoreBrightness's backlight service), not yet tried on the tablet.
    bool fBuiltin;
    IOService *fDpu;                  // retained once found
    const OSSymbol *fDpuFlipSymbol;
    uint64_t fDpuLookupNext;          // mach time of the next lookup while none was found
    uint64_t fFlips, fFlipCopies;
    // native-gop-display-flip-lossless=1 (default 0): an '&BGA' frame (WindowServer's framebuffers on 27.3) is offered to PianoDpu as
    // plain 'BGRA' at its plane 0 (gopcompose::flipLayout); off, PianoDpu refuses it by format and it is copied as before.
    // The switch is also machdep.native_gop_flip_lossless (root writes 0/1, flip mode only): one boot compares copied and flipped frames.
    bool fLosslessLayoutLogged;
    bool fFlipUbwc = false;
    bool fFlipUbwcAdv = false;
    bool fUbwcLayoutLogged = false;
    bool fSurfaceGeomLogged = false;
    bool fHwCursorMode = false;
    bool fMultiLayerMode = false;                 // piano-dpu-multilayer=1 (opt-in 3-layer VIG0+VIG1 + DMA1/2 overlay + DMA0 cursor)
    volatile bool fOverlayRuntimeDisabled = false; // set if PianoDpu returns kPianoDpuFlipOverlayOff (runtime sysctl=0 rollback)
    uint8_t fLayerArg = 0;
    uint8_t fMaxLayers = 1;
    gopcompose::LayerRoles fLayerRoles{};
    uint64_t fLosslessFlips;
    uint64_t fUbwcFlips = 0;
    uint64_t fHwCursorFlips = 0;
    uint64_t fCursorFlipRequests = 0;
    uint64_t fHwCursorRefusals = 0;
    uint64_t fOverlayFlips = 0;
    uint64_t fOverlayRefusals = 0;
    uint64_t fMultiLayerVerifyRefusals = 0;
    IOSurface *fFlippedSurface = nullptr;         // copy thread: last flipped base surface (retained while DPU scans it)
    gopcompose::BaseGeometry fFlippedGeometry{};  // copy thread: geometry used when fFlippedSurface was flipped
    bool fFlippedUbwc = false;                    // copy thread: whether fFlippedSurface is scanned as UBWC4
    IOSurface *fFlippedOverlay = nullptr;         // copy thread: last flipped overlay MPO surface (retained while DPU scans it)
    gopcompose::BaseGeometry fFlippedOverlayGeometry{};
    void setFlippedSurface(IOSurface *surface, const gopcompose::BaseGeometry &geometry, bool ubwc = false);
    void setFlippedOverlay(IOSurface *surface, const gopcompose::BaseGeometry &geometry);
    static constexpr unsigned kAnchorCacheSlots = 8;
    struct AnchorPaSlot {
        IOSurface *surface = nullptr;
        IOMemoryDescriptor *memory = nullptr;
        uint64_t length = 0;
        uint64_t anchorPa = 0;
        uint64_t middlePa = 0;
        uint64_t lastPa = 0;
        uint32_t pages = 0;
        uint64_t seq = 0;
    };
    IOLock *fAnchorLock = nullptr;  // leaf lock for fPacing->anchorCache[] (never nested with fCopyLock, fSwapWaitLock, or GPU calls)
    bool lookupOrWireSurfaceKey(IOSurface *surface, IOMemoryDescriptor *memory, MuyuGpuSurfaceKey *out);
    uint64_t lookupOrWireAnchorPa(IOSurface *surface, IOMemoryDescriptor *memory);
    void clearAnchorCache();
    struct CursorFlipInfo {
        const Pointer *pointer = nullptr;
    };
    struct OverlayFlipInfo {
        IOSurface *surface = nullptr;
        gopcompose::BaseGeometry geometry{};
    };
    bool hasGpuUbwcCompanion(IOSurface *surface);
    bool dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool producerComplete = false,
                 const gopcompose::BaseGeometry *geometry = nullptr, const CursorFlipInfo *cursor = nullptr,
                 bool cursorOnlyReuse = false, const OverlayFlipInfo *contentOverlay = nullptr);
    // The PianoDpu callouts, each off without its boot argument (and then nothing of this runs):
    //   piano-dpu-pcc=1|2       swap_set_color_matrix / set_gamma_table: logged (their raw bytes, B1d-0) and handed to PianoDpu's
    //                           PCC (PianoDpuColorMatrix / PianoDpuGammaTable); 2 also lets PianoDpu read a whole 0xc0c-byte table
    //   piano-dpu-panel=1|2     each display power change handed to PianoDpu (PianoDpuPanel: level 1 light / level 2 full cold)
    //   piano-dpu-refresh=auto  each frame shown handed to PianoDpu (PianoDpuSwap: its 60/120 Hz policy)
    // The service is found by class like the backlight's (no link dependency), retained once found, in fields of their own.
    static constexpr unsigned kColorFunctions = gopcolor::kSwapColorFunctions, kGammaWords = 771;
    uint32_t fDpuPcc;
    bool fDpuPanel, fDpuSwaps, fDpuIdleCopies;
    IOService *fDpuSlices;            // retained once found (the flip's fDpu is the copy thread's)
    const OSSymbol *fDpuSwapSymbol;
    uint64_t fDpuSlicesLookupNext;
    uint32_t fColorCalls, fColorChanges, fColorSeen, fGammaCalls, fGammaChanges, fGammaHash;
    bool fGammaCached = false;
    uint32_t fColorFunction[kColorFunctions];
    uint64_t fColorLast[kColorFunctions][9];
    IOReturn fColorResult[kColorFunctions] = {}, fGammaResult = kIOReturnSuccess;
    // native-gop-display-color-log=1 (default 0; GopColorLog.h): set_matrix / setBrightnessCorrection logged; without color-log
    // both return kIOReturnSuccess (matching S8E) to avoid WindowServer per-frame retry/log spam.
    bool fColorLog, fDpuNightShift;
    bool fNightShiftCorr = false;     // native-gop-display-night-shift-corr=1 (default 0: avoid double-dimming on top of backlight)
    uint32_t fMatrixCalls, fMatrixChanges, fMatrixHash, fCorrectionCalls, fCorrectionChanges, fCorrectionLast;
    IOService *dpuService(bool now);
    IOReturn nightShiftCall(const char *name, void *value = nullptr);
    // The copy's cost (boot-arg native-gop-display-copy=BITS, default 0: nothing of this runs). A copy is ~20-39 ms for 3200x2136
    // BGRA, most of it reading the surface (uncached).
    //   bit 0: (since 2026-11-12 the default, native-gop-display-refresh=1) a frame whose copy waited for the GPU's fence and saw it
    //          retired needs no refresh copies but the last (tick 30); with native-gop-display-refresh=2 it brings that back
    //   bit 1: surfaces mapped cacheable, the rows each job reads cleaned and invalidated by VA (DC CIVAC) after the fence wait and
    //          before the read, so the read streams through the cache instead of single uncached loads
    static constexpr uint32_t kCopyFencedRefresh = 1, kCopyCachedRead = 2;
    uint32_t fCopyMode;
    uint32_t fCopyThreads = 6;
    bool fCopyThreadsSysctl = false;
    // native-gop-display-copy-ab=1 (2026-11-14, one-boot A/B of copy mode bit 1): every report period the work loop asks for the
    // other read mode (fCopyModeWanted), the copy thread takes it before its next job (its surface maps let go, so the next jobs map
    // them again the new way), and each whole-frame copy's read time is counted by the mode it really used (fAbReads/fAbReadNs:
    // [0] uncached, [1] cached), printed in the period line.
    bool fCopyAB = false;
    volatile uint32_t fCopyModeWanted = 0;
    uint64_t fAbReads[2] = {}, fAbReadNs[2] = {}, fAbCopyNs[2] = {}, fAbSwitches = 0;
    bool fCachedMapRefused;
    // Surface maps (surfaceBytes, all boot): prepared read-only because their own direction was refused; not prepared or not mapped
    // (each such frame reads black: its "cannot map" line).
    uint64_t fReadOnlyPrepares = 0, fMapFailures = 0;
    uint64_t fRefreshSkipped, fInvalidateNs, fInvalidates;
    IOService *ensureGpu(bool force = false);
    bool gpuFrameActive() const { return __atomic_load_n(&fGpuFrameMode, __ATOMIC_ACQUIRE) == 1u; }
    void probeGpuFrame(IOService *gpu);
    IOReturn waitGpuFrame(Job &job, uint32_t *fence, bool *handled, bool onFenceThread = false);
    bool showCursor(Job &job);
    void recordPresented(uint64_t content, uint64_t serial, bool latched, uint64_t latchAbs);
    bool gpuFence(uint32_t *fence, uint32_t *retiredOut = nullptr);
    bool querySurfaceFences(IOSurface *layer0, IOSurface *layer1, IOSurface *layer2, uint32_t *issued, uint32_t *retired, uint32_t *status);
    bool gpuHoldSnapshot(DisplayHoldSnapshot *out);
    uint64_t gpuHoldWatermark();
    IOReturn waitGpuHold(uint64_t watermark, DisplayHoldWaitResult *out);
    void armGpuFenceDeadline(uint32_t fence, bool noteActivity = true);
    bool waitGpuFence(uint32_t fence, bool *answered, bool *abortedOut = nullptr);
    bool gpuRetired(uint32_t fence);
    bool fenceAbortRequested() const
    {
        return __atomic_load_n(&fCopyStop, __ATOMIC_ACQUIRE) ||
               __atomic_load_n(&fFenceAbortForPower, __ATOMIC_ACQUIRE) != 0u;
    }
    void signalFenceAbortForPower(bool abort)
    {
        __atomic_store_n(&fFenceAbortForPower, abort ? 1u : 0u, __ATOMIC_SEQ_CST);
        if (abort) {
            const uintptr_t ch = __atomic_load_n(&fActiveFenceWakeChannel, __ATOMIC_SEQ_CST);
            if (ch)
                thread_wakeup(reinterpret_cast<event_t>(ch));
            thread_wakeup(reinterpret_cast<event_t>(&fGpuFencePollMode));
        }
    }
    const OSSymbol *fGpuFrameSymbol = nullptr;
    const OSSymbol *fGpuFrameAliasSymbol = nullptr;
    volatile uint8_t fGpuFrameMode = 0;   // 0: unknown, 1: GpuFrame active (muyu-gpu-turnip=1), 2: legacy fallback
    volatile uint8_t fGpuFrameUseAlias = 0;
    uint64_t fGpuFrameWaits = 0, fGpuFrameWaitNs = 0, fGpuFrameWaitMaxNs = 0, fGpuFrameUnfinished = 0;
    const OSSymbol *fGpuHoldSymbol = nullptr;
    const OSSymbol *fGpuSurfaceFencesSymbol = nullptr;
    const OSSymbol *fGpuScanoutClaimSymbol = nullptr;
    const OSSymbol *fGpuDeadlineSymbol = nullptr;
    const OSSymbol *fGpuTimeoutSymbol = nullptr;
    const OSSymbol *fGpuUbwcSymbol = nullptr;
    const OSSymbol *fDpuVsyncSymbol = nullptr;
    struct PacingAux {
        gopcompose::PanelRetry panelRetry{};
        bool policyBlank = false;  // work loop only
        AnchorPaSlot anchorCache[kAnchorCacheSlots]{};
        uint64_t anchorCacheSeq = 0;
        goprelatch::Relatch relatch{};
        goplatch::LatchTracker latchTracker{};
        gopcompose::VerifySwapStats verifySwapStats{};
        goprefresh::PeriodEstimator periodTracker{};
        gopcompose::SwapSyncTable swapSync{};
        gopswap::SwapChainTimeline swapTimeline{};
        gopswap::PresentFeedbackTracker presentFeedback{};
        uint64_t surfaceSyncElided = 0;
        uint64_t surfaceSyncTargeted = 0;
        uint64_t surfaceSyncHoldElided = 0;
        uint64_t surfaceSyncHoldNarrowed = 0;
        uint64_t surfaceSyncFallback = 0;
        uint64_t timedDeferred = 0;
        uint64_t latchupBroken = 0;
        gopcompose::WakeBacklightGate wakeBacklightGate{};
    };
    PacingAux *fPacing = nullptr;   // heap-allocated alongside fInFlight (keeps sizeof(NativeGopDisplay) <= 16 KiB)
    bool fSurfaceSync = true;       // native-gop-display-surface-sync=1 (0 falls back to coarse DisplayHold / global fence)
    bool fPeriodEstEnabled = true;  // native-gop-display-period-est=1 (0 uses nominal period)
    bool fTimedPresent = true;      // native-gop-display-timed-present=1 (0 disables requested-presentation deferral)
    bool fAntiLatchup = true;       // native-gop-display-anti-latchup=1 (0 disables Darwin 26/27 2-frame 60 Hz latch-up breaker)
    IOTimerEventSource *fRelatchTimer = nullptr;
    bool fInRelatchGo = false;
    static void relatchFired(OSObject *owner, IOTimerEventSource *timer);
    IOInterruptEventSource *fVsyncEvent = nullptr;
    bool fDpuVsyncRegistered = false;
    bool fHwVsyncLive = false;
    volatile uint64_t fVsyncAbs = 0;
    volatile uint64_t fVsyncPrevAbs = 0;
    volatile uint64_t fVsyncSeq = 0;
    volatile uint64_t fLastLatchAbs = 0;
    volatile uint64_t fLastLatchSerial = 0;
    uint64_t fCalibratedPeriodAbs = 0;
    uint64_t fLastVsyncNotifyAbs = 0;
    uint64_t fPendingRelbufAbs = 0;
    bool fPendingFlipLatched = false;
    bool fPendingBootBack = false;
    uint32_t fScanoutSwapID = 0;      // work loop: swap ID currently latched on DPU VIG0+VIG1 scanout
    volatile uint32_t fDeferRelbuf = 0;  // atomic: machdep.native_gop_defer_relbuf (0: release on complete, 1: defer until next latch)
    static int deferRelbufSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    void flushScanoutSwap(uint64_t tsAbs);
    volatile uint64_t fPendingShownMeta = 0;  // (content32 << 2) | (latched << 1) | valid
    uint64_t fHwVsyncTicks = 0;
    bool vsyncClientsWanted() const;
    uint64_t effectivePeriodAbs() const;
    void dispatchVsyncNotify(uint64_t edgeAbs, uint64_t periodAbs);
    bool swapNotDue(IOMFBSwapIORequest *swap);
    IOService *lookupDpuForVsync(bool allowThrottle);
    void ensureDpuVsync();
    void dpuVsyncActivity();
    void dpuVsyncDisable();
    static void vsyncIrqCallback(void *context, uint64_t tsAbs, uint64_t seq);
    static void vsyncAction(OSObject *, IOInterruptEventSource *, int);
    IOLock *fSwapWaitLock = nullptr;
    bool fSwapWaitStopping = false;
    uint32_t fSwapWaitActive = 0;
    uint32_t fSubmittingSwaps = 0;
    bool anySwapQueueActive() const;
    void finishSwap(uint32_t swapID);
    void reconcileIdle_gated();
    void recordVblankEdge(uint64_t edgeAbs, uint64_t hwSeq);
    void wakeSwapWaiters();
    void stopSwapWaiters();
    SwapInfo fSwapInfo[kSwapInfoRing];   // held while kSwapInfoHeld is set, sent in order afterwards
    // The frame on screen (fPipe's layer 0) is composed again on a few ticks after its swap (1, 2, 4, 8, 16, 30): a renderer that
    // swapped before its work was done (a GPU) is shown complete once it finishes. Only while the family keeps it on screen (it does
    // not hand a surface on a layer back to WindowServer); a frame whose fence wait saw the GPU done needs only the last.
    unsigned fSwapInfoRead, fSwapInfoWrite;
    // D6 (, package/PianoDp/DpFake.h): the second instance, matched by the personality whose
    // NativeGopDisplayRole is "piano-dp-fake". It has no framebuffer: a RAM surface stands in (its copies and thumbnails go there,
    // nothing scans it out), none of the panel's callouts run (backlight, PianoDpu), and it starts disconnected until the plug
    // schedule connects it (connected from the start with piano-dp-fake-boot=1). Its VBL timer stops while it is disconnected.
    bool fExternal;                   // this instance is D6's second display
    bool fPlugged;                    // its hot-plug state as last notified
    static inline NativeGopDisplay *sDisplays[2] = {};   // 0: internal panel, 1: external display
    unsigned displaySlot() const { return fExternal ? 1u : 0u; }
    uint32_t litHz() const
    {
        return __atomic_load_n(&fDisplayOn, __ATOMIC_ACQUIRE) &&
                       (!fExternal || __atomic_load_n(&fPlugged, __ATOMIC_ACQUIRE))
                   ? __atomic_load_n(&fRefreshHz, __ATOMIC_ACQUIRE)
                   : 0u;
    }
    pianodp::FakeConfig fFake;
    uint32_t fPlugStep;               // the next step of the schedule
    IOBufferMemoryDescriptor *fRamSurface;
    IOTimerEventSource *fPlugTimer;
    const char *logTag() const {return fExternal ? "-ext" : "";}
    bool setupRamSurface();
    static void plugFired(OSObject *, IOTimerEventSource *);
};

OSDefineMetaClassAndStructors(NativeGopDisplay, IOMobileFramebufferLegacy)

// machdep.native_gop_flip_lossless: the '&BGA' plane-0 flip switch at run time (seeded from native-gop-display-flip-lossless,
// registered once, in flip mode only; by hand: sudo sysctl machdep.native_gop_flip_lossless=0|1). Filled in at run time like
// Sm8750Policy's: an OID's parent and handler are signed pointers on arm64e.
namespace {
volatile uint32_t gFlipLossless;
struct sysctl_oid gOidFlipLossless;
bool gOidFlipLosslessRegistered;

int sysctlFlipLossless(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = int(__atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    __atomic_store_n(&gFlipLossless, v ? 1u : 0u, __ATOMIC_RELEASE);
    IOLog("NativeGopDisplay: flip mode: '&BGA' plane-0 flips %s (machdep.native_gop_flip_lossless=%d)\n", v ? "on" : "off", v ? 1 : 0);
    return 0;
}
}  // namespace

SYSCTL_DECL(_machdep);

static void registerFlipLosslessSysctl()
{
    if (gOidFlipLosslessRegistered)
        return;
    gOidFlipLosslessRegistered = true;
    struct sysctl_oid &o = gOidFlipLossless;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg1 = nullptr;
    o.oid_arg2 = 0;
    o.oid_name = "native_gop_flip_lossless";
    o.oid_handler = sysctlFlipLossless;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay: '&BGA' frames flipped from plane 0 (1) or copied (0)";
    o.oid_version = SYSCTL_OID_VERSION;
    o.oid_refcnt = 0;
    sysctl_register_oid(&o);
}

namespace {
volatile uint32_t gEarlyDoneMode = gopearly::kModeOff;
gopearly::State gEarlyDone;
IOLock *gFrameHistLock = nullptr;
char gFrameHistBuf[256] = "mode=0 on=0 early=0 late=0 eng=0 arrivals=0 ahead=0 arr=0/0/0/0/0/0/0/0/0 lat=0/0/0/0";
struct sysctl_oid gOidEarlyDone;
struct sysctl_oid gOidFrameHist;
bool gOidEarlyDoneRegistered = false;

int sysctlEarlyDone(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = int(__atomic_load_n(&gEarlyDoneMode, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v < 0 || v > int(gopearly::kModeAdaptive))
        return EINVAL;
    __atomic_store_n(&gEarlyDoneMode, uint32_t(v), __ATOMIC_RELEASE);
    IOLog("NativeGopDisplay: early_done mode=%d (machdep.native_gop_display_early_done)\n", v);
    return 0;
}

int sysctlFrameHist(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    char copy[256];
    if (gFrameHistLock) {
        IOLockLock(gFrameHistLock);
        strlcpy(copy, gFrameHistBuf, sizeof copy);
        IOLockUnlock(gFrameHistLock);
    } else {
        strlcpy(copy, "unavailable", sizeof copy);
    }
    return sysctl_handle_string(oidp, copy, sizeof copy, req);
}
}  // namespace

static void registerEarlyDoneSysctls()
{
    if (gOidEarlyDoneRegistered)
        return;
    gOidEarlyDoneRegistered = true;
    gFrameHistLock = IOLockAlloc();
    struct sysctl_oid &oe = gOidEarlyDone;
    oe.oid_parent = &sysctl__machdep_children;
    oe.oid_number = OID_AUTO;
    oe.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oe.oid_arg1 = nullptr;
    oe.oid_arg2 = 0;
    oe.oid_name = "native_gop_display_early_done";
    oe.oid_handler = sysctlEarlyDone;
    oe.oid_fmt = "I";
    oe.oid_descr = "NativeGopDisplay: layer-0 early completion (0=off default, 1=always, 2=adaptive)";
    oe.oid_version = SYSCTL_OID_VERSION;
    oe.oid_refcnt = 0;
    sysctl_register_oid(&oe);

    struct sysctl_oid &oh = gOidFrameHist;
    oh.oid_parent = &sysctl__machdep_children;
    oh.oid_number = OID_AUTO;
    oh.oid_kind = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oh.oid_arg1 = nullptr;
    oh.oid_arg2 = 0;
    oh.oid_name = "native_gop_display_frame_hist";
    oh.oid_handler = sysctlFrameHist;
    oh.oid_fmt = "A";
    oh.oid_descr = "NativeGopDisplay: frame arrival and late-frame histogram (read-only)";
    oh.oid_version = SYSCTL_OID_VERSION;
    oh.oid_refcnt = 0;
    sysctl_register_oid(&oh);
}

namespace {
int32_t gOpd2404DpuUbwcScanout = 0;
uint32_t gUbwcScanoutEverEnabled = 0;
uint32_t gUbwcQueryFailClosed = 0;
struct sysctl_oid gOidUbwcScanout;
bool gOidUbwcScanoutRegistered = false;

int sysctlUbwcScanout(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = int(__atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v < 0 || v > 2)
        return EINVAL;
    if (v > 0)
        __atomic_store_n(&gUbwcScanoutEverEnabled, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gOpd2404DpuUbwcScanout, int32_t(v), __ATOMIC_RELEASE);
    IOLog("NativeGopDisplay: machdep.opd2404_dpu_ubwc_scanout=%d\n", v);
    return 0;
}
}  // namespace

static void registerUbwcScanoutSysctl()
{
    if (gOidUbwcScanoutRegistered)
        return;
    gOidUbwcScanoutRegistered = true;
    struct sysctl_oid &o = gOidUbwcScanout;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg1 = nullptr;
    o.oid_arg2 = 0;
    o.oid_name = "opd2404_dpu_ubwc_scanout";
    o.oid_handler = sysctlUbwcScanout;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay: DPU UBWC4 scanout mode (0=off, 1=auto, 2=deferred-companion)";
    o.oid_version = SYSCTL_OID_VERSION;
    o.oid_refcnt = 0;
    sysctl_register_oid(&o);
}

static void unregisterUbwcScanoutSysctl()
{
    if (!gOidUbwcScanoutRegistered)
        return;
    sysctl_unregister_oid(&gOidUbwcScanout);
    gOidUbwcScanoutRegistered = false;
}

static int gpuFenceDeadlineSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *mode = static_cast<uint32_t *>(arg);
    int value = __atomic_load_n(mode, __ATOMIC_ACQUIRE) == gopfence::Deadline;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(mode, value == 1 ? gopfence::Deadline : gopfence::Legacy, __ATOMIC_RELEASE);
    return 0;
}

namespace {
struct sysctl_oid gVblIdleStopOid;
struct sysctl_oid gVblZeroClientOid;
struct sysctl_oid gVblStatsOid;
struct sysctl_oid gVerifySwapStatsOid;
struct sysctl_oid gDeferRelbufOid;
struct sysctl_oid gRefreshHzOid;
NativeGopDisplay *volatile gRefreshSysctlDisplay = nullptr;
}  // namespace

int NativeGopDisplay::refreshHzSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    if (req->newptr && !kauth_cred_issuser(kauth_cred_get()))
        return EPERM;
    NativeGopDisplay *display = __atomic_load_n(&gRefreshSysctlDisplay, __ATOMIC_ACQUIRE);
    if (!display)
        return ENODEV;
    int value = static_cast<int>(__atomic_load_n(&display->fActiveRefreshHzAtomic, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!goppacing::isDynamicVfpHz(static_cast<uint32_t>(value), display->fAllow144Hz))
        return EINVAL;
    switch (display->enqueueDynamicRefresh(static_cast<uint32_t>(value))) {
    case goppacing::AsyncRefreshState::EnqueueResult::Queued:
    case goppacing::AsyncRefreshState::EnqueueResult::Coalesced:
    case goppacing::AsyncRefreshState::EnqueueResult::AlreadyActive:
        return 0;
    case goppacing::AsyncRefreshState::EnqueueResult::InvalidRate:
        return EINVAL;
    case goppacing::AsyncRefreshState::EnqueueResult::Stopping:
        return EBUSY;
    case goppacing::AsyncRefreshState::EnqueueResult::Unsupported:
    case goppacing::AsyncRefreshState::EnqueueResult::Locked:
        return ENOTSUP;
    }
    return ENOTSUP;
}

int NativeGopDisplay::deferRelbufSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *display = static_cast<NativeGopDisplay *>(arg);
    int value = __atomic_load_n(&display->fDeferRelbuf, __ATOMIC_ACQUIRE) ? 1 : 0;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    const bool enabled = value != 0;
    __atomic_store_n(&display->fDeferRelbuf, enabled ? 1u : 0u, __ATOMIC_RELEASE);
    bool wakeupWorkLoop = false;
    if (IOLock *const lock = __atomic_load_n(&display->fSwapWaitLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        if (display->fPacing) {
            display->fPacing->swapTimeline.setDeferRelbuf(enabled);
            if (!enabled)
                display->fPacing->swapTimeline.setActiveScanout(0);
            if (display->fSwapWaitActive != 0)
                thread_wakeup(reinterpret_cast<event_t>(&display->fPacing->swapTimeline));
        }
        wakeupWorkLoop = !enabled && !display->fSwapWaitStopping;
        IOLockUnlock(lock);
    }
    if (wakeupWorkLoop && display->fJobDone)
        display->fJobDone->interruptOccurred(nullptr, nullptr, 0);
    return 0;
}

void NativeGopDisplay::flushScanoutSwap(uint64_t tsAbs)
{
    if (IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lock);
        if (fPacing) {
            fPacing->swapTimeline.setActiveScanout(0);
            if (fSwapWaitActive != 0)
                thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
        }
        IOLockUnlock(lock);
    }
    const uint32_t prev = fScanoutSwapID;
    fScanoutSwapID = 0;
#if NATIVE_GOP_IOMFB_ABI == 2
    if (!fExternal && prev) {
        const uint64_t t = tsAbs ? tsAbs : mach_absolute_time();
        (void)iomfbRelbufInfoDispatch(this, prev, t, t);
    }
#else
    (void)tsAbs;
    (void)prev;
#endif
}

int NativeGopDisplay::vblIdleStopSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *self = static_cast<NativeGopDisplay *>(arg);
    const int32_t cur = __atomic_load_n(&self->fVblIdleStopOverride, __ATOMIC_ACQUIRE);
    int value = goprefresh::resolveIdleStop(self->fFlipMode, self->fVblIdleStop, cur) ? 1 : 0;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(&self->fVblIdleStopOverride, value, __ATOMIC_RELEASE);
    return 0;
}

int NativeGopDisplay::vblZeroClientSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *self = static_cast<NativeGopDisplay *>(arg);
    int value = __atomic_load_n(&self->fVblZeroClientMode, __ATOMIC_ACQUIRE) != 0 ? 1 : 0;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(&self->fVblZeroClientMode, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

int NativeGopDisplay::vblStatsSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *self = static_cast<NativeGopDisplay *>(arg);
    const auto source = static_cast<goprefresh::VblSource>(__atomic_load_n(&self->fVblSourceLast, __ATOMIC_ACQUIRE));
    const int32_t overrideVal = __atomic_load_n(&self->fVblIdleStopOverride, __ATOMIC_ACQUIRE);
    const uint32_t idleStopEff = goprefresh::resolveIdleStop(self->fFlipMode, self->fVblIdleStop, overrideVal) ? 1u : 0u;
    const uint32_t zeroClient = __atomic_load_n(&self->fVblZeroClientMode, __ATOMIC_ACQUIRE) != 0 ? 1u : 0u;
    const uint32_t hwLive = __atomic_load_n(&self->fVblHwLiveLast, __ATOMIC_ACQUIRE);
    const uint32_t vsyncClients = __atomic_load_n(&self->fVblVsyncClientsLast, __ATOMIC_ACQUIRE);
    const uint32_t graceLeft = __atomic_load_n(&self->fVblGraceLeftLast, __ATOMIC_ACQUIRE);
    const uint64_t hwFires = __atomic_load_n(&self->fVblHwFiresTotal, __ATOMIC_ACQUIRE);
    const uint64_t swFires = __atomic_load_n(&self->fVblSwFiresTotal, __ATOMIC_ACQUIRE);
    const uint64_t idleStops = __atomic_load_n(&self->fVblIdleStopsTotal, __ATOMIC_ACQUIRE);
    const uint64_t darkStops = __atomic_load_n(&self->fVblDarkStopsTotal, __ATOMIC_ACQUIRE);
    const uint32_t noteVblCalls = __atomic_load_n(&self->fNoteVblCalls, __ATOMIC_RELAXED);
    const uint64_t pllAnchor = self->fPacing ? self->fPacing->latchTracker.vsyncPllAnchor : 0ull;
    const uint64_t coarseOvershoots = self->fPacing ? self->fPacing->latchTracker.coarseOvershoots : 0ull;
    const uint64_t hwVblankLatches = self->fPacing ? self->fPacing->latchTracker.hwVblankLatches : 0ull;
    char buf[384];
    snprintf(buf, sizeof(buf),
             "vbl_source=%s vbl_mode=%u vbl_idle_stop=%u zero_client=%u hw_live=%u vsync_clients=%u "
             "vbl_fires=%llu vbl_hw_fires=%llu vbl_sw_fires=%llu vbl_idle_stops=%llu vbl_dark_stops=%llu "
             "grace_left=%u note_vbl=%u note_vbl_calls=%u pipeline2=%u pll_anchor=%llu coarse_overshoots=%llu hw_vblank_latches=%llu",
             goprefresh::vblSourceName(source), self->fVblMode, idleStopEff, zeroClient, hwLive, vsyncClients,
             hwFires + swFires, hwFires, swFires, idleStops, darkStops, graceLeft,
             (self->fRefreshContract && self->fNoteVblWanted && (&iomfbNoteVBL != nullptr)) ? 1u : 0u,
             noteVblCalls, self->fPipeline2Stage ? 1u : 0u,
             (unsigned long long)pllAnchor, (unsigned long long)coarseOvershoots, (unsigned long long)hwVblankLatches);
    return sysctl_handle_string(oid, buf, sizeof(buf), req);
}

int NativeGopDisplay::verifySwapStatsSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *self = static_cast<NativeGopDisplay *>(arg);
    if (!self->fPacing) {
        char empty[] = "calls=0 ok=0 rej=0";
        return sysctl_handle_string(oid, empty, sizeof(empty), req);
    }
    const auto &st = self->fPacing->verifySwapStats;
    const uint64_t calls = __atomic_load_n(&st.totalCalls, __ATOMIC_RELAXED);
    const uint64_t ok = __atomic_load_n(&st.accepted, __ATOMIC_RELAXED);
    const uint64_t rej = __atomic_load_n(&st.rejected, __ATOMIC_RELAXED);
    const uint32_t lastIdx = __atomic_load_n(&st.lastReason, __ATOMIC_ACQUIRE);
    const uint32_t lastSwap = __atomic_load_n(&st.lastRejectSwapID, __ATOMIC_RELAXED);
    const uint32_t lastDetail = __atomic_load_n(&st.lastRejectDetail, __ATOMIC_RELAXED);
    const char *lastName = lastIdx < gopcompose::VerifySwapStats::kReasonCount
                               ? gopcompose::verifySwapRefusalName(static_cast<gopcompose::VerifySwapRefusal>(lastIdx))
                               : "none";
    char buf[384];
    snprintf(buf, sizeof(buf),
             "calls=%llu ok=%llu rej=%llu kind_other=%llu topo=%llu ov_rt_off=%llu bc_attr=%llu "
             "unk_base=%llu base_fmt=%llu ov_attr=%llu ov_ubwc=%llu ov_fmt=%llu ov_scale=%llu ov_geom=%llu "
             "last_reason=%s last_swap=%u last_detail=%#x",
             (unsigned long long)calls, (unsigned long long)ok, (unsigned long long)rej,
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::SlotKindOther),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::TopologyZOrder),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::OverlayRuntimeOff),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::BaseOrCursorAttrs),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::UnknownRetainedBase),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::BaseFormatLayout),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::OverlayAttrsOrTransform),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::OverlayUbwc),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::OverlayFormat),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::OverlayScaled),
             (unsigned long long)st.countOf(gopcompose::VerifySwapRefusal::OverlayGeometry),
             lastName, lastSwap, lastDetail);
    return sysctl_handle_string(oid, buf, sizeof(buf), req);
}

static IOPMPowerState gPowerStates[2] = {   // AppleParavirtDisplay's gPowerState
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

// The ADT node under the nub (the AppleParavirtGPU nub is the provider, its provider the /arm-io node).
static IORegistryEntry *adtNode(IOService *provider)
{
    return provider ? provider->getProvider() : nullptr;
}

static bool adtNumber(IORegistryEntry *node, const char *key, uint64_t *value)
{
    OSData *data = node ? OSDynamicCast(OSData, node->getProperty(key)) : nullptr;
    if (!data || (data->getLength() != 4 && data->getLength() != 8))
        return false;
    *value = data->getLength() == 4 ? *static_cast<const uint32_t *>(data->getBytesNoCopy())
                                    : *static_cast<const uint64_t *>(data->getBytesNoCopy());
    return true;
}

// D6's boot arguments as one configuration (package/PianoDp/DpFake.h): armed only with piano-dp >= 1 and piano-dp-fake=S or
// piano-dp-fake-boot=1.
static pianodp::FakeConfig fakeFromBootArgs()
{
    pianodp::FakeArgs a;
    PE_parse_boot_argn("piano-dp", &a.dp, sizeof(a.dp));
    PE_parse_boot_argn("piano-dp-fake", &a.plug, sizeof(a.plug));
    PE_parse_boot_argn("piano-dp-fake-boot", &a.boot, sizeof(a.boot));
    PE_parse_boot_argn("piano-dp-fake-unplug", &a.unplug, sizeof(a.unplug));
    PE_parse_boot_argn("piano-dp-fake-cycles", &a.cycles, sizeof(a.cycles));
    PE_parse_boot_argn("piano-dp-fake-primary", &a.primary, sizeof(a.primary));
    char mode[32] = {}, mm[32] = {};
    if (PE_parse_boot_arg_str("piano-dp-fake-mode", mode, sizeof(mode)))
        a.mode = mode;
    if (PE_parse_boot_arg_str("piano-dp-fake-mm", mm, sizeof(mm)))
        a.mm = mm;
    return pianodp::fakeConfig(a);
}

// Whether this display takes the nub: the ADT node's native-gop-display marker (configs/k27-gop-display.toml, only in the ADT made with
// make-piano-adt.py --gop-display) says yes, boot-arg native-gop-display overrides it (0: leave the nub to another display driver,
// 1: take it), and never when an /arm-io/virtio-gpu exists.
IOService *NativeGopDisplay::probe(IOService *provider, SInt32 *score)
{
    // D6's personality (NativeGopDisplayExternal) is probed on every boot: silent and refused without its arguments.
    OSString *role = OSDynamicCast(OSString, getProperty("NativeGopDisplayRole"));
    fExternal = role && role->isEqualTo("piano-dp-fake");
    if (fExternal) {
        fFake = fakeFromBootArgs();
        if (!fFake.armed)
            return nullptr;
    }
    IORegistryEntry *node = adtNode(provider);
    uint64_t marker = 0;
    unsigned enabled = adtNumber(node, "native-gop-display", &marker) && marker;
    PE_parse_boot_argn("native-gop-display", &enabled, sizeof(enabled));
    IORegistryEntry *virtio = IORegistryEntry::fromPath("/arm-io/virtio-gpu", gIODTPlane);
    const char *refusal = virtio ? "a virtio-gpu is present (the VM): DroidVMDisplay's display takes the nub"
                        : !enabled ? (marker ? "off (boot-arg native-gop-display=0): DroidVMDisplay's display takes the nub"
                                             : "the nub's ADT node is not marked native-gop-display: DroidVMDisplay's display takes the nub")
                        : nullptr;
    OSSafeReleaseNULL(virtio);
    GOPLOG("probe on %s (ADT %s): %s\n", provider ? provider->getName() : "?", node ? node->getName() : "?",
          refusal ? refusal : "taking it");
    if (refusal)
        return nullptr;
    return IOMobileFramebufferLegacy::probe(provider, score);
}

// The boot framebuffer: PE_state.video (DarwinBoot's boot_args Video, the GOP). The ADT node may describe it too (framebuffer-*):
// a mismatch is logged, and the ADT's description stands in only when the platform has no console info at all.
bool NativeGopDisplay::readFramebuffer()
{
    IORegistryEntry *node = adtNode(getProvider());
    uint64_t base = 0, width = 0, height = 0, stride = 0, size = 0;
    const bool described = adtNumber(node, "framebuffer-base", &base) && adtNumber(node, "framebuffer-width", &width) &&
                           adtNumber(node, "framebuffer-height", &height) && adtNumber(node, "framebuffer-stride", &stride);
    adtNumber(node, "framebuffer-size", &size);
    memset(&fVideo, 0, sizeof(fVideo));
    if (getPlatform()->getConsoleInfo(&fVideo) == kIOReturnSuccess && fVideo.v_baseAddr) {
        fVideoPhys = fVideo.v_baseAddr & ~3UL;
        GOPLOG("boot framebuffer %#llx %lux%lu row %lu depth %lu\n", fVideoPhys, fVideo.v_width, fVideo.v_height,
              fVideo.v_rowBytes, fVideo.v_depth);
        if (described && (base != fVideoPhys || width != fVideo.v_width || height != fVideo.v_height || stride != fVideo.v_rowBytes))
            GOPLOG("the ADT describes %#llx %llux%llu row %llu instead; the boot framebuffer stands\n", base, width,
                  height, stride);
    } else if (described) {
        GOPLOG("no console info; the ADT's framebuffer %#llx %llux%llu row %llu\n", base, width, height, stride);
        fVideoPhys = base;
        fVideo.v_baseAddr = base;
        fVideo.v_width = width;
        fVideo.v_height = height;
        fVideo.v_rowBytes = stride;
        fVideo.v_depth = 32;
    } else {
        GOPLOG("no boot framebuffer (no console info, no ADT framebuffer-* description)\n");
        return false;
    }
    if (fVideo.v_depth != 32 || !fVideo.v_width || !fVideo.v_height || fVideo.v_width > 16384 || fVideo.v_height > 16384 ||
        fVideo.v_rowBytes < fVideo.v_width * 4) {
        GOPLOG("unusable framebuffer: depth %lu, %lux%lu row %lu (needs 32-bit linear)\n", fVideo.v_depth,
              fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes);
        return false;
    }
    if (size && fVideo.v_rowBytes * fVideo.v_height > size)
        GOPLOG("the framebuffer (%lu bytes) is larger than the ADT's region (%llu bytes)\n",
              fVideo.v_rowBytes * fVideo.v_height, size);
    return true;
}

// Eight vertical bars, white yellow cyan green magenta red blue black (boot-arg native-gop-display-bars=1): the channel order checks.
void NativeGopDisplay::drawBars()
{
    static const uint32_t colors[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (unsigned long y = 0; y < fVideo.v_height; y++) {
        auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (unsigned long x = 0; x < fVideo.v_width; x++)
            row[x] = colors[x * 8 / fVideo.v_width];
    }
}

bool NativeGopDisplay::start(IOService *provider)
{
    fPresented = fPresentedContent = fPresentedFlips = fPresentedCopies = 0;
    fFramesSelectedPublished = fFramesSelectedPublishedAbs = 0;
    fPresentedPublished = 0;
    fFramesShownPublishedAbs = 0;
    nanoseconds_to_absolutetime(1000000000ull, &fFramePropIntervalAbs);
    setProperty("frames-shown", uint64_t(0), 64);
    setProperty("frames-shown-definition", "distinct content: DPU target latched or completed framebuffer copy; not full panel scan");
    fStatusLog = goprefresh::kDefaultStatusLog;
    PE_parse_boot_argn("native-gop-display-status", &fStatusLog, sizeof(fStatusLog));
    fFrameInfoEnabled = MuyuConfig::get("native-gop-frameinfo", uint32_t(1)) != 0u;
    IORegistryEntry *node = adtNode(provider);
    GOPLOG("start on %s (ADT %s)\n", provider->getName(), node ? node->getName() : "?");
    uint64_t number = 0;
    fRefreshHz = adtNumber(node, "refresh-hz", &number) ? static_cast<uint32_t>(number) : 60;
    uint32_t contract = 1;
    PE_parse_boot_argn("native-gop-display-120", &contract, sizeof(contract));
    fRefreshContract = contract == 1 && !fExternal;   // D6's second display keeps its own timing (fFake.hz)
    if (fRefreshContract)
        fRefreshHz = 120;
    PE_parse_boot_argn("native-gop-display-hz", &fRefreshHz, sizeof(fRefreshHz));
    if (fRefreshHz < 30 || fRefreshHz > 240)
        fRefreshHz = 60;
    uint32_t idleRefresh = 0;
    if (!fExternal)
        PE_parse_boot_argn("piano-dpu-idle-refresh", &idleRefresh, sizeof(idleRefresh));
    fVrrMinHz = goprefresh::defaultVrrMinHz(fExternal, idleRefresh);
    if (!fExternal)
        PE_parse_boot_argn("native-gop-display-vrr-min-hz", &fVrrMinHz, sizeof(fVrrMinHz));
    uint32_t explicitFalse = 0;
    PE_parse_boot_argn("native-gop-display-explicit-false", &explicitFalse, sizeof(explicitFalse));
    fExplicitFalse = explicitFalse == 1 && !fExternal;
    uint32_t modes = 0;
    PE_parse_boot_argn("piano-dpu-modes", &modes, sizeof(modes));
    fDpuModeHz = fExternal ? 0 : pianodpu::modes::bootModeHz(modes);
    uint32_t multiModes = 1;
    PE_parse_boot_argn("native-gop-display-modes", &multiModes, sizeof(multiModes));
    fAllowMultiModes = !fExternal && multiModes != 0;
    uint32_t allow144 = 0;
    PE_parse_boot_argn("native-gop-display-144", &allow144, sizeof(allow144));
    fAllow144Hz = !fExternal && (allow144 == 1 || fDpuModeHz == pianodpu::modes::kHighModeHz);
    uint32_t dynRefresh = fAllowMultiModes ? 1u : 0u;
    PE_parse_boot_argn("native-gop-display-dyn-refresh", &dynRefresh, sizeof(dynRefresh));
    fDynRefresh = !fExternal && fRefreshContract && dynRefresh != 0 &&
                  (fAllowMultiModes || goppacing::isDynamicVfpHz(fDpuModeHz, fAllow144Hz));
    uint32_t noteVbl = 1;
    PE_parse_boot_argn("native-gop-display-note-vbl", &noteVbl, sizeof(noteVbl));
    fNoteVblWanted = !fExternal && noteVbl != 0;
    uint32_t hwScale = 1;
    PE_parse_boot_argn("native-gop-hw-scale", &hwScale, sizeof(hwScale));
    PE_parse_boot_argn("native-gop-display-hwscale", &hwScale, sizeof(hwScale));
    fHwScaleMode = goprefresh::parseHwScaleMode(hwScale);
    uint32_t builtin = 1;
    PE_parse_boot_argn("native-gop-display-builtin", &builtin, sizeof(builtin));
    fBuiltin = builtin == 1 && !fExternal;   // D6's second display stays external
    fWidthMM = adtNumber(node, "panel-width-mm", &number) ? static_cast<uint32_t>(number) : 239;
    fHeightMM = adtNumber(node, "panel-height-mm", &number) ? static_cast<uint32_t>(number) : 163;
    char mm[32] = {};
    if (PE_parse_boot_arg_str("native-gop-display-mm", mm, sizeof(mm))) {
        uint32_t w = 0, h = 0;
        const char *c = mm;
        while (*c >= '0' && *c <= '9')
            w = w * 10 + uint32_t(*c++ - '0');
        if (*c == 'x')
            for (++c; *c >= '0' && *c <= '9';)
                h = h * 10 + uint32_t(*c++ - '0');
        if (w >= 50 && w <= 2000 && h >= 50 && h <= 2000) {
            fWidthMM = w;
            fHeightMM = h;
        }
    }
    if (fWidthMM < 50 || fWidthMM > 2000 || fHeightMM < 50 || fHeightMM > 2000) {
        fWidthMM = 239;
        fHeightMM = 163;
    }
    // native-gop-display-refresh: 0 none, 1 (default) all six after a frame no fence covered and only the last after one it did,
    // 2 all six after every frame (the default before 2026-11-12; native-gop-display-copy bit 0 brings it back to 1).
    fRefreshPolicy = gopcompose::kRefreshUncovered;
    PE_parse_boot_argn("native-gop-display-refresh", &fRefreshPolicy, sizeof(fRefreshPolicy));
    if (fRefreshPolicy > gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    // native-gop-display-defer: 0 a swap completes at once (before 2026-11-12), 1 at once unless the copy thread reads a surface it
    // takes off the screen, 2 (default) once its own job is done (flip mode's rule): a surface goes back to WindowServer only after
    // the copy of the frame that replaced it.
    fDefer = gopcompose::kDeferAlways;
    PE_parse_boot_argn("native-gop-display-defer", &fDefer, sizeof(fDefer));
    if (fDefer > gopcompose::kDeferAlways)
        fDefer = gopcompose::kDeferAlways;
    // native-gop-display-cursor: 0 layer 1 (the cursor) not drawn (before 2026-11-12), 1 (default) its glyph rectangle blended at the
    // layer's origin, 2 the whole cursor surface (should IOSurface's extents ever be wrong).
    fCursorMode = 1;
    PE_parse_boot_argn("native-gop-display-cursor", &fCursorMode, sizeof(fCursorMode));
    fGpuFenceWaitMs = 2000;
    PE_parse_boot_argn("native-gop-display-gpu-fence-ms", &fGpuFenceWaitMs, sizeof(fGpuFenceWaitMs));
    if (fGpuFenceWaitMs < 10 || fGpuFenceWaitMs > 10000)
        fGpuFenceWaitMs = 2000;
    fThumbPeriod = 30;
    PE_parse_boot_argn("native-gop-display-thumb", &fThumbPeriod, sizeof(fThumbPeriod));
    fThumbLimit = 3;   // the console ring is 7 MiB and a thumbnail is about 3 KB: a few say what the panel showed
    PE_parse_boot_argn("native-gop-display-thumbs", &fThumbLimit, sizeof(fThumbLimit));
    unsigned gpuFence = 1;
    PE_parse_boot_argn("native-gop-display-gpu-fence", &gpuFence, sizeof(gpuFence));
    fGpuFences = gpuFence != 0;
    unsigned surfSync = 1;
    PE_parse_boot_argn("native-gop-display-surface-sync", &surfSync, sizeof(surfSync));
    fSurfaceSync = surfSync != 0 && fGpuFences && !fExternal;
    unsigned periodEst = 1;
    PE_parse_boot_argn("native-gop-display-period-est", &periodEst, sizeof(periodEst));
    fPeriodEstEnabled = periodEst != 0 && !fExternal;
    unsigned timedPresent = 1;
    PE_parse_boot_argn("native-gop-display-timed-present", &timedPresent, sizeof(timedPresent));
    fTimedPresent = timedPresent != 0 && !fExternal;
    unsigned antiLatchup = 1;
    PE_parse_boot_argn("native-gop-display-anti-latchup", &antiLatchup, sizeof(antiLatchup));
    fAntiLatchup = antiLatchup != 0 && !fExternal;
    unsigned relatchArg = 1;
    PE_parse_boot_argn("native-gop-display-relatch", &relatchArg, sizeof(relatchArg));
    PE_parse_boot_argn("native-gop-relatch", &relatchArg, sizeof(relatchArg));
    uint32_t relatchPollUs = 200u;
    PE_parse_boot_argn("native-gop-display-relatch-poll-us", &relatchPollUs, sizeof(relatchPollUs));
    if (relatchPollUs < 50u) relatchPollUs = 50u;
    if (relatchPollUs > 2000u) relatchPollUs = 2000u;
    uint32_t relatchGuardUs = 1000u;
    PE_parse_boot_argn("native-gop-display-relatch-guard-us", &relatchGuardUs, sizeof(relatchGuardUs));
    if (relatchGuardUs < 250u) relatchGuardUs = 250u;
    if (relatchGuardUs > 4000u) relatchGuardUs = 4000u;
    uint64_t relatchPollAbs = 0, relatchGuardAbs = 0, relatchMaxGuardAbs = 0, oneMsAbs = 0;
    nanoseconds_to_absolutetime(uint64_t(relatchPollUs) * 1000ull, &relatchPollAbs);
    nanoseconds_to_absolutetime(uint64_t(relatchGuardUs) * 1000ull, &relatchGuardAbs);
    nanoseconds_to_absolutetime(goprefresh::periodNs(fRefreshHz) / 2ull, &relatchMaxGuardAbs);
    nanoseconds_to_absolutetime(1000000ull, &oneMsAbs);
    fGpuFrameSymbol = OSSymbol::withCStringNoCopy(kGpuFrameFunction);
    fGpuFrameAliasSymbol = OSSymbol::withCStringNoCopy(kGpuFrameFunctionAlias);
    fGpuFenceSymbol = OSSymbol::withCStringNoCopy("native-adreno-fences");
    fGpuHoldSymbol = OSSymbol::withCStringNoCopy("native-adreno-display-hold");
    fGpuSurfaceFencesSymbol = OSSymbol::withCStringNoCopy(kMuyuGpuSurfaceFencesFunction);
    fGpuScanoutClaimSymbol = OSSymbol::withCStringNoCopy(kMuyuGpuScanoutClaimFunction);
    fGpuDeadlineSymbol = OSSymbol::withCStringNoCopy("piano-gpu-fence-deadline");
    fGpuTimeoutSymbol = OSSymbol::withCStringNoCopy("piano-gpu-fence-timeout");
    fGpuUbwcSymbol = OSSymbol::withCStringNoCopy("muyu-gpu-ubwc");
    fDpuVsyncSymbol = OSSymbol::withCStringNoCopy(kPianoDpuVsyncFunction);
    fCopyMode = kCopyCachedRead;
    PE_parse_boot_argn("native-gop-display-copy", &fCopyMode, sizeof(fCopyMode));
    fCopyThreads = 6;
    PE_parse_boot_argn("native-gop-display-copy-threads", &fCopyThreads, sizeof(fCopyThreads));
    if (fCopyThreads < 1 || fCopyThreads > 6)
        fCopyThreads = 6;
    if (!fExternal) {
        __atomic_store_n(&gCopyThreads, fCopyThreads, __ATOMIC_RELEASE);
        registerNativeGopCopyThreadsSysctl();
        fCopyThreadsSysctl = true;
        uint32_t earlyMode = gopearly::kModeOff;
        PE_parse_boot_argn("native-gop-display-early-done", &earlyMode, sizeof(earlyMode));
        if (earlyMode > gopearly::kModeAdaptive)
            earlyMode = gopearly::kModeOff;
        uint32_t holdMs = gopearly::kDefaultHoldMs;
        PE_parse_boot_argn("native-gop-display-early-hold-ms", &holdMs, sizeof(holdMs));
        if (holdMs < gopearly::kMinHoldMs) holdMs = gopearly::kMinHoldMs;
        if (holdMs > gopearly::kMaxHoldMs) holdMs = gopearly::kMaxHoldMs;
        fEarlyHoldMs = holdMs;
        fEarlyDone = &gEarlyDone;
        fEarlyDone->init(earlyMode, goprefresh::periodNs(fRefreshHz), uint64_t(holdMs) * 1000000ull, 1000000ull);
        __atomic_store_n(&gEarlyDoneMode, earlyMode, __ATOMIC_RELEASE);
        registerEarlyDoneSysctls();
        fTrace = &gDisplayTrace;
        if (!gDisplayTraceRegistered) {
            erhaiTraceRegister(gDisplayTraceOids, "erhai_trace_display_on", "erhai_trace_display", displayTraceControl, displayTraceRead);
            gDisplayTraceRegistered = true;
        }
    }
    unsigned copyAB = 0;
    PE_parse_boot_argn("native-gop-display-copy-ab", &copyAB, sizeof(copyAB));
    fCopyAB = copyAB != 0;
    fCopyModeWanted = fCopyMode;
    if (fExternal) {   // D6: its own timing and size; nothing scans the RAM surface, so no refresh copies; none of the panel's callouts
        fRefreshHz = fFake.hz;
        fWidthMM = fFake.widthMm;
        fHeightMM = fFake.heightMm;
        fRefreshPolicy = gopcompose::kRefreshOff;
        GOPLOG("D6 (piano-dp-fake): a second display %ux%u@%u, %ux%u mm, primary %u, %s; RAM-backed, no hardware touched%s%s\n",
               fFake.width, fFake.height, fFake.hz, fFake.widthMm, fFake.heightMm, fFake.primary,
               fFake.atBoot ? "connected from its start" : "disconnected until its plug timer", *fFake.note ? "; " : "", fFake.note);
        // Other drivers find the panel's display by class (PianoBacklight, PianoKeyboard, Sm8750Policy, PianoSensors, PianoTouch);
        // with two instances that lookup may return this one. It publishes no display power, and D6's images run none of them.
        GOPLOG("D6: drivers that look NativeGopDisplay up by class may find this instance: test it without them\n");
    }
    // The display power's capability for its readers, before the service registers: each change of
    // piano-display-power is messaged, so Sm8750Policy (and any other reader) needs no polling. D6's instance publishes neither.
    if (!fExternal)
        setProperty("piano-display-power-messages", true);
    // Damage copies (2026-11-12, §5c): native-gop-display-damage=0 brings back every frame copied whole and, unless
    // native-gop-display-vbl says otherwise, the 60 Hz tick while the display is on.
    fDamageMode = 1;
    PE_parse_boot_argn("native-gop-display-damage", &fDamageMode, sizeof(fDamageMode));
    if (fDamageMode > 1)
        fDamageMode = 1;
    if (fExternal)   // D6's RAM surface: nothing scans it, nothing to save
        fDamageMode = 0;
    fPipe.damage = fDamageMode != 0;
    fDamageFullS = 60;
    PE_parse_boot_argn("native-gop-display-damage-full", &fDamageFullS, sizeof(fDamageFullS));
    if (fDamageFullS > 3600)
        fDamageFullS = 60;
    fAuditState = 0x9e3779b9u;
    unsigned vbl = fDamageMode ? 2 : 1;
    PE_parse_boot_argn("native-gop-display-vbl", &vbl, sizeof(vbl));
    fVblMode = vbl;
    fVblDarkStop = vbl != 0 && !fExternal;
    fVblIdleStop = vbl >= 2 && !fExternal;
    fVblIdleStopOverride = -1;
    unsigned vblZeroClient = 0;
    PE_parse_boot_argn("native-gop-display-vbl-zero-client", &vblZeroClient, sizeof(vblZeroClient));
    fVblZeroClientMode = (vblZeroClient != 0 && !fExternal) ? 1u : 0u;
    fVblClientGate.reset();
    unsigned backlight = 2;
    PE_parse_boot_argn("erhai-backlight", &backlight, sizeof(backlight));
    fBacklightCallout = backlight >= 2 && !fExternal;
    fDpuPcc = fExternal ? 0 : 2;
    if (!fExternal)
        PE_parse_boot_argn("piano-dpu-pcc", &fDpuPcc, sizeof(fDpuPcc));
    unsigned colorLog = 0;
    PE_parse_boot_argn("native-gop-display-color-log", &colorLog, sizeof(colorLog));
    unsigned nightShift = 0;
    PE_parse_boot_argn("native-gop-display-night-shift", &nightShift, sizeof(nightShift));
    unsigned nightShiftCorr = 0;
    PE_parse_boot_argn("native-gop-display-night-shift-corr", &nightShiftCorr, sizeof(nightShiftCorr));
    fDpuNightShift = gopcolor::nightShiftEnabled(nightShift, fExternal);
    fNightShiftCorr = gopcolor::nightShiftCorrEnabled(nightShiftCorr, fDpuNightShift);
    fColorLog = (colorLog == 1 && !fExternal) || fDpuNightShift;
    if (fDpuNightShift) {
        if (!fDpuPcc) fDpuPcc = 2;   // compose gamma and location-9 in the same PCC
        GOPLOG("night shift: set_matrix (slot 309, location 9) routed to PianoDpu (brightness-corr=%u)\n",
               fNightShiftCorr ? 1u : 0u);
    } else if (fColorLog)
        GOPLOG("color log: set_matrix (slot 309) and setBrightnessCorrection (slot 314) logged, then answered success "
               "(native-gop-display-color-log=1; nothing applied)\n");
    unsigned dpuPanel = 2;
    PE_parse_boot_argn("piano-dpu-panel", &dpuPanel, sizeof(dpuPanel));
    fDpuPanel = gopcompose::dpuPanelEnabled(dpuPanel, fExternal);
    if (fDpuPanel) {
        unsigned touch = 1;
        if (!PE_parse_boot_argn("muyu-touch", &touch, sizeof(touch)))
            PE_parse_boot_argn("piano-touch", &touch, sizeof(touch));
        // MuyuTouch acknowledges a park immediately if its hardware thread has exited.
        fPanelWantsTouch = touch != 0;
    }
    char dpuRefresh[16] = {};
    fDpuSwaps = !fExternal && PE_parse_boot_arg_str("piano-dpu-refresh", dpuRefresh, sizeof(dpuRefresh)) && !strcmp(dpuRefresh, "auto");
    fDpuIdleCopies = !fExternal && pianoperf::idleRefreshRequested();
    if (fDpuPcc || fDpuPanel || fDpuSwaps || fDpuIdleCopies) {
        fDpuSwapSymbol = OSSymbol::withCStringNoCopy("PianoDpuSwap");
        GOPLOG("PianoDpu callouts:%s%s%s\n", fDpuPcc ? " colour matrices and gamma tables (piano-dpu-pcc)" : "",
              fDpuPanel ? " display power (piano-dpu-panel)" : "", fDpuSwaps ? " frames shown (piano-dpu-refresh=auto)" : "");
    }
    if ((fCopyMode & kCopyFencedRefresh) && fRefreshPolicy == gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    if (fCopyAB)
        GOPLOG("copy A/B: surface reads uncached and cached by turns, one report period each (native-gop-display-copy-ab); "
              "the period line counts each copy by the mode it used\n");
    if (fCopyMode)
        GOPLOG("copy mode %#x:%s%s (native-gop-display-copy)\n", fCopyMode,
              fCopyMode & kCopyFencedRefresh ? " refresh copies only when no GPU fence covered the frame (and the last one)" : "",
              fCopyMode & kCopyCachedRead ? " cached surface reads with DC CIVAC first" : "");
    GOPLOG("parallel row copy: %u workers (native-gop-display-copy-threads), runtime sysctl machdep.native_gop_display_copy_threads (1..6)\n",
           fCopyThreads);
    // Flip mode is on by default where PianoDpu serves flips (piano-dpu=2 with piano-dpu-flip=4 or more, 2026-11-12): the ladder's
    // last step needs no argument of this driver; native-gop-display-flip=0 keeps the copy, =1 asks PianoDpu whatever its level.
    unsigned dpuLevel = 2, dpuFlip = 4;
    PE_parse_boot_argn("piano-dpu", &dpuLevel, sizeof(dpuLevel));
    PE_parse_boot_argn("piano-dpu-flip", &dpuFlip, sizeof(dpuFlip));
    unsigned flip = dpuLevel >= 2 && dpuFlip >= 4 ? 1 : 0;
    PE_parse_boot_argn("native-gop-display-flip", &flip, sizeof(flip));
    fFlipMode = flip != 0 && !fExternal;
    if (fFlipMode) {
        unsigned irq = 1, status = 0;
        PE_parse_boot_argn("native-gop-fence-irq", &irq, sizeof(irq));
        PE_parse_boot_argn("piano-dpu-status", &status, sizeof(status));
        fGpuFenceIrq = irq != 0;
        fGpuWaitLog = status != 0;
        fDpuFlipSymbol = OSSymbol::withCString(kPianoDpuFlipFunction);
        fFlipMode = fDpuFlipSymbol != nullptr;
        fDefer = gopcompose::kDeferAlways;
        GOPLOG("flip mode (native-gop-display-flip): each swap's surface to PianoDpu's flip (piano-dpu=2 "
              "piano-dpu-flip=4), copied when refused or while a cursor is on the panel; a swap completes once on the panel\n");
        unsigned lossless = 1;
        PE_parse_boot_argn("native-gop-display-flip-lossless", &lossless, sizeof(lossless));
        __atomic_store_n(&gFlipLossless, lossless ? 1u : 0u, __ATOMIC_RELEASE);
        if (lossless)
            GOPLOG("flip mode: '&BGA' plane-0 flips enabled (native-gop-display-flip-lossless=1): plane 0's offset and row bytes are "
                  "offered as linear 'BGRA'; other layouts are copied\n");
        unsigned ubwc = 2;
        PE_parse_boot_argn("piano-dpu-ubwc", &ubwc, sizeof(ubwc));
        PE_parse_boot_argn("native-gop-display-flip-ubwc", &ubwc, sizeof(ubwc));
        fFlipUbwc = fFlipMode && (ubwc != 0);
        if (!fExternal) {
            if (ubwc != 0)
                __atomic_store_n(&gUbwcScanoutEverEnabled, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&gOpd2404DpuUbwcScanout, int32_t(ubwc <= 2u ? ubwc : 2u), __ATOMIC_RELEASE);
        }
        unsigned ubwcAdv = 0;
        PE_parse_boot_argn("piano-dpu-ubwc-adv", &ubwcAdv, sizeof(ubwcAdv));
        PE_parse_boot_argn("native-gop-display-flip-ubwc-adv", &ubwcAdv, sizeof(ubwcAdv));
        fFlipUbwcAdv = fFlipUbwc && (ubwcAdv != 0);
        unsigned hwCursor = gopcompose::kDefaultHwCursorEnabled;
        PE_parse_boot_argn("piano-dpu-cursor", &hwCursor, sizeof(hwCursor));
        PE_parse_boot_argn("native-gop-display-hw-cursor", &hwCursor, sizeof(hwCursor));
        fHwCursorMode = gopcompose::resolveHwCursorMode(fFlipMode, fCursorMode, hwCursor);
        unsigned multiLayerArg = 0;
        PE_parse_boot_argn("piano-dpu-multilayer", &multiLayerArg, sizeof(multiLayerArg));
        fMultiLayerMode = (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal && fFlipMode && fHwCursorMode && multiLayerArg != 0);
        unsigned layerArg = 0;
        PE_parse_boot_argn("native-gop-display-layers", &layerArg, sizeof(layerArg));
        fLayerArg = static_cast<uint8_t>(layerArg <= 3 ? layerArg : 0);
        if (fFlipUbwc || fHwCursorMode || fMultiLayerMode)
            GOPLOG("flip mode: hw-cursor=%u ubwc=%u (ubwc-adv=%u) multilayer=%u\n", fHwCursorMode ? 1u : 0u,
                   fFlipUbwc ? 1u : 0u, fFlipUbwcAdv ? 1u : 0u, fMultiLayerMode ? 1u : 0u);
        if (fFlipMode) {
            registerFlipLosslessSysctl();
            registerUbwcScanoutSysctl();
            GOPLOG("flip mode: machdep.native_gop_flip_lossless=%u machdep.opd2404_dpu_ubwc_scanout=%d\n",
                   lossless ? 1u : 0u, __atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE));
        }
    }
    // Keep native-gop-defer-relbuf=1 by default in flip mode: DPU VIG0+VIG1 actively scans the
    // latched UBWC4 surface for the full refresh period [VSync_N, VSync_{N+1}). Releasing relbuf
    // and completing swap_wait(mode 0) at VSync_N (defer=0) risks mid-scanout GPU writes on 2-buffer
    // fallback or fast back-to-back frames, causing tearing / UBWC4 decode faults (kPianoDpuFlipUbwc).
    // With ca-triple-buffer=1 + 2-stage swap pipelining (fenceLoop + copyLoop), defer=1 stays tear-free
    // while keeping full 120 Hz throughput, and machdep.native_gop_defer_relbuf remains live-tunable.
    unsigned deferRelbuf = fFlipMode ? 1u : 0u;
    PE_parse_boot_argn("native-gop-defer-relbuf", &deferRelbuf, sizeof(deferRelbuf));
    const bool deferRelbufOn = !fExternal && fFlipMode && deferRelbuf != 0u;
    __atomic_store_n(&fDeferRelbuf, deferRelbufOn ? 1u : 0u, __ATOMIC_RELEASE);
    fScanoutSwapID = 0;
    if (fPacing)
        fPacing->swapTimeline.setDeferRelbuf(deferRelbufOn);
    unsigned pipelineArg = 1u;
    PE_parse_boot_argn("native-gop-display-pipeline", &pipelineArg, sizeof(pipelineArg));
    fPipeline2Stage = !fExternal && fFlipMode && pipelineArg != 0u;
    fFenceThreadDone = true;
    unsigned hdr = gopcolor::kDefaultHdrEnabled;
    PE_parse_boot_argn("native-gop-display-hdr", &hdr, sizeof(hdr));
    fHdrMode = hdr;
    fHdrEnabled = gopcolor::hdrEnabled(hdr);
    fGpuWaitLog = fGpuWaitLog || fStatusLog;
    static const char *const deferNames[3] = {"at once (native-gop-display-defer=0)",
                                              "at once unless the copy thread reads a surface it takes off the screen",
                                              "once its frame or cursor is on the panel"};
    static const char *const refreshNames[3] = {"none", "after frames no GPU fence covered (the last only after covered ones)",
                                                "after every frame"};
    GOPLOG("composition: layer 0 the frame, layer 1 the cursor %s; a swap completes %s; refresh copies %s; a frame is copied only "
           "once the GPU retired its fence (hang guard %u ms)\n",
           fCursorMode == 0 ? "not drawn (native-gop-display-cursor=0)" : fCursorMode == 2 ? "blended, its whole surface" :
                                                                                            "blended (its glyph rectangle, premultiplied alpha)",
           deferNames[fDefer], refreshNames[fRefreshPolicy], fGpuFenceWaitMs);
    if (fDamageMode)
        GOPLOG("damage: a fence-covered frame whose swap names its dirty region recomposes only that region and the cursor's (its "
               "refreshes what was drawn since the last whole one); %u panel pixels outside it are checked after each, one that "
               "differs turns damage off for the boot; the whole panel again every %u s while frames come%s; the VBL tick %s "
               "(native-gop-display-damage=0: every frame whole, as before)\n", gopcompose::kAuditPoints, fDamageFullS,
               fDamageFullS ? "" : " (0: never)", fVblIdleStop ? "stops while nothing moves" : "runs while the display is on");
    else if (!fExternal)
        GOPLOG("damage copies off (native-gop-display-damage=0): every frame composed whole; the VBL tick %s\n",
               fVblIdleStop ? "stops while nothing moves (native-gop-display-vbl=2)" : "runs while the display is on");
    if (fExternal) {
        if (!setupRamSurface()) {
            provider->setProperty("DisplayPortCount", 1ULL, 32);   // WindowServer then waits for the panel alone
            GOPLOG("not published: the nub reports 1 display port again\n");
            return false;
        }
    } else {
        if (!readFramebuffer())
            return false;
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(fVideoPhys, fVideo.v_rowBytes * fVideo.v_height,
                                                                             kIODirectionInOut);
        if (memory) {
            fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            memory->release();
        }
        if (!fScanoutMap) {
            GOPLOG("cannot map the framebuffer at %#llx\n", fVideoPhys);
            return false;
        }
        fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
        GOPLOG("framebuffer mapped write-combined at %p (%lu bytes)\n", fScanout, fVideo.v_rowBytes * fVideo.v_height);
    }
    // The panel until WindowServer's first frame (GopCompose.h startPlan): a verbose boot's text console keeps the framebuffer as it
    // drew it (it repaints only what changes, so a colour under it stays around the text, crossed by lines: the bluish background of
    // 2026-11-12), a graphics boot's is cleared to black; native-gop-display-fill=0xRRGGBB paints a colour, -bars=1 the colour bars.
    // The boot console stops drawing at WindowServer's first frame.
    unsigned bars = 0;
    PE_parse_boot_argn("native-gop-display-bars", &bars, sizeof(bars));
    uint32_t fillRgb = 0;
    const bool fillGiven = PE_parse_boot_argn("native-gop-display-fill", &fillRgb, sizeof(fillRgb));
    int verbose = 0;
    uint32_t vcText = 0;
    PE_parse_boot_argn("-v", &verbose, sizeof(verbose));
    PE_parse_boot_argn("vc-text", &vcText, sizeof(vcText));
    const bool textConsole = !fExternal && gopcompose::textConsole(fVideo.v_display, verbose != 0, vcText);
    const gopcompose::StartPlan plan = gopcompose::startPlan(bars != 0, fillGiven, fillRgb, textConsole);
    if (plan.kind == gopcompose::StartFill::Bars) {
        drawBars();
    } else if (plan.kind != gopcompose::StartFill::Keep) {
        for (unsigned long y = 0; y < fVideo.v_height; y++) {
            auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
            for (unsigned long x = 0; x < fVideo.v_width; x++)
                row[x] = plan.pixel;
        }
    }
    switch (plan.kind) {
    case gopcompose::StartFill::Bars:
        GOPLOG("framebuffer shows the colour bars\n");
        break;
    case gopcompose::StartFill::Colour:
        GOPLOG("framebuffer filled with #%06x (native-gop-display-fill)%s\n", plan.pixel & 0xffffff,
               textConsole ? "; the verbose console's text is drawn over it, around which the colour stays" : "");
        break;
    case gopcompose::StartFill::Keep:
        GOPLOG("framebuffer left to the boot console's text (%s) until WindowServer's first frame\n",
               verbose ? "-v" : vcText ? "vc-text" : "no graphics mode");
        break;
    case gopcompose::StartFill::Black:
        GOPLOG("framebuffer cleared to black\n");
        break;
    }
    unsigned shot = 0;
    fShotEnabled = !fExternal && PE_parse_boot_argn("native-gop-display-shot", &shot, sizeof shot) && shot == 1;
    unsigned snapshot = 0;
    fShotDiagnostics = fShotEnabled && PE_parse_boot_argn("piano-dpu-snapshot", &snapshot, sizeof snapshot) && snapshot == 1;
    fShotRegistered = false;
    fShotEpoch = 0;
    fShotBusy = {};
    fCopyLock = IOLockAlloc();
    fSwapWaitLock = IOLockAlloc();
    fAnchorLock = IOLockAlloc();
    __atomic_store_n(&fDpuStopping, false, __ATOMIC_RELEASE);
    if (!fExternal) {
        fDpuSwitchLock = IOLockAlloc();
        fDpuRefreshCall = thread_call_allocate_with_options(
            dpuRefreshWorker, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    }
    fSwapWaitStopping = false;
    fSwapWaitActive = 0;
    fSubmittingSwaps = 0;
    thread_t copier = nullptr;
    fInFlight = static_cast<InFlightQueue *>(IOMalloc(sizeof(InFlightQueue)));
    if (fInFlight)
        *fInFlight = InFlightQueue{};
    const goprelatch::Mode effectiveRelatchMode =
        goprelatch::resolveMode(relatchArg, fFlipMode, fExternal, fSurfaceSync);
    if (!fExternal) {
        GOPLOG("scanout pacing: surface-sync=%u period-est=%u timed-present=%u anti-latchup=%u relatch=%u (arg=%u flip=%u poll=%u us guard=%u us)\n",
               fSurfaceSync ? 1u : 0u, fPeriodEstEnabled ? 1u : 0u, fTimedPresent ? 1u : 0u,
               fAntiLatchup ? 1u : 0u, static_cast<unsigned>(effectiveRelatchMode), relatchArg,
               fFlipMode ? 1u : 0u, relatchPollUs, relatchGuardUs);
    }
    fPacing = static_cast<PacingAux *>(IOMalloc(sizeof(PacingAux)));
    if (fPacing) {
        *fPacing = PacingAux{};
        fPacing->swapSync.reset();
        fPacing->swapTimeline.reset();
        fPacing->presentFeedback.reset();
        fPacing->latchTracker.reset();
        fPacing->verifySwapStats.reset();
        fPacing->relatch.init(effectiveRelatchMode, relatchPollAbs, relatchGuardAbs,
                              relatchMaxGuardAbs > relatchGuardAbs ? relatchMaxGuardAbs : relatchGuardAbs, oneMsAbs);
    }
    if (!fInFlight || !fPacing || !fCopyLock || !fSwapWaitLock || !fAnchorLock ||
        (!fExternal && (!fDpuSwitchLock || !fDpuRefreshCall)) ||
        kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
        GOPLOG("no copy thread\n");
        if (fDpuRefreshCall) {
            thread_call_cancel_wait(fDpuRefreshCall);
            thread_call_free(fDpuRefreshCall);
            fDpuRefreshCall = nullptr;
        }
        if (fDpuSwitchLock) {
            IOLockFree(fDpuSwitchLock);
            fDpuSwitchLock = nullptr;
        }
        if (fPacing) {
            IOFree(fPacing, sizeof(PacingAux));
            fPacing = nullptr;
        }
        if (fInFlight) {
            IOFree(fInFlight, sizeof(InFlightQueue));
            fInFlight = nullptr;
        }
        if (fAnchorLock)
            IOLockFree(fAnchorLock);
        fAnchorLock = nullptr;
        if (fCopyLock)
            IOLockFree(fCopyLock);
        fCopyLock = nullptr;
        if (fSwapWaitLock)
            IOLockFree(fSwapWaitLock);
        fSwapWaitLock = nullptr;
        OSSafeReleaseNULL(fScanoutMap);
        OSSafeReleaseNULL(fRamSurface);
        fScanout = nullptr;
        if (fExternal)
            provider->setProperty("DisplayPortCount", 1ULL, 32);
        return false;
    }
    thread_deallocate(copier);
    if (fPipeline2Stage) {
        thread_t fencer = nullptr;
        IOLockLock(fCopyLock);
        fFenceThreadDone = false;
        IOLockUnlock(fCopyLock);
        if (kernel_thread_start(fenceThreadMain, this, &fencer) == KERN_SUCCESS) {
            thread_deallocate(fencer);
            GOPLOG("copy thread started (2-stage fence+present pipeline active; native-gop-display-pipeline=1)\n");
        } else {
            IOLockLock(fCopyLock);
            fPipeline2Stage = false;
            fFenceThreadDone = true;
            IOLockWakeup(fCopyLock, &fReadySlot, true);
            IOLockUnlock(fCopyLock);
            GOPLOG("copy thread started (fence thread spawn failed; falling back to 1-stage copyLoop)\n");
        }
    } else {
        GOPLOG("copy thread started\n");
    }
    __atomic_store_n(&sDisplays[displaySlot()], this, __ATOMIC_RELEASE);
    // IOMobileFramebufferLegacy::start waits for IOSurfaceRoot, calls start_hardware, creates the default surface and registers.
    // DpuFlip distinguishes real cursor motion from a cursor-only reshow.
    fPointerInput.prepare(/*displayInput=*/false);
    if (!IOMobileFramebufferLegacy::start(provider)) {
        GOPLOG("IOMobileFramebufferLegacy::start failed\n");
        __atomic_store_n(&sDisplays[displaySlot()], nullptr, __ATOMIC_RELEASE);
        stopCopies();
        if (fInFlight) {
            InFlightQueue::Entry e;
            while (fInFlight->popDone(UINT64_MAX, &e)) {
                at<IOMFBSwapIORequest *>(this, kCurrentSwap) = e.swap;
                swap_complete_gated();
                finishSwap(e.id);
            }
            __atomic_store_n(&fInFlightCount, 0u, __ATOMIC_RELEASE);
            IOFree(fInFlight, sizeof(InFlightQueue));
            fInFlight = nullptr;
        }
        stopSwapWaiters();
        __atomic_store_n(&fDpuStopping, true, __ATOMIC_RELEASE);
        if (fDpuRefreshCall) {
            thread_call_cancel_wait(fDpuRefreshCall);
            thread_call_free(fDpuRefreshCall);
            fDpuRefreshCall = nullptr;
        }
        IOCommandGate *gateRef = nullptr;
        if (fDpuSwitchLock) {
            IOLockLock(fDpuSwitchLock);
            fAsyncRefresh.beginStop();
            gateRef = fDpuGateRef;
            fDpuGateRef = nullptr;
            IOLockUnlock(fDpuSwitchLock);
            IOLockFree(fDpuSwitchLock);
            fDpuSwitchLock = nullptr;
        }
        OSSafeReleaseNULL(gateRef);
        if (fPacing) {
            IOFree(fPacing, sizeof(PacingAux));
            fPacing = nullptr;
        }
        fPointerInput.finish();
        OSSafeReleaseNULL(fBacklight);
        OSSafeReleaseNULL(fScanoutMap);
        OSSafeReleaseNULL(fRamSurface);
        fScanout = nullptr;
        if (fExternal)
            provider->setProperty("DisplayPortCount", 1ULL, 32);
        return false;
    }
    if (fShotEnabled)
        registerShot();
    if (gopfence::deadlineControlAvailable(fDpuModeHz, fRefreshHz, fFlipMode, fGpuFences && fGpuFenceSymbol)) {
        auto &oid = fGpuFencePollOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fGpuFencePollMode;
        oid.oid_name = "native_gop_fence_deadline";
        oid.oid_handler = gpuFenceDeadlineSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay 120 Hz fence poll sleep (0 legacy, 1 system-critical)";
        oid.oid_version = SYSCTL_OID_VERSION;
        __atomic_store_n(&fGpuFencePollMode, gopfence::Deadline, __ATOMIC_RELEASE);
        sysctl_register_oid(&oid);
        GOPLOG("%u Hz GPU fence poll: machdep.native_gop_fence_deadline=1 (root writes 0/1)\n", fRefreshHz);
    }
    if (!fExternal) {
        auto initOid = [this](struct sysctl_oid &oid, const char *name, int kind, int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                              const char *fmt, const char *descr) {
            bzero(&oid, sizeof(oid));
            oid.oid_parent = &sysctl__machdep_children;
            oid.oid_number = OID_AUTO;
            oid.oid_kind = kind;
            oid.oid_arg1 = this;
            oid.oid_name = name;
            oid.oid_handler = handler;
            oid.oid_fmt = fmt;
            oid.oid_descr = descr;
            oid.oid_version = SYSCTL_OID_VERSION;
            sysctl_register_oid(&oid);
        };
        initOid(gVblIdleStopOid, "native_gop_display_vbl_idle_stop",
                static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
                vblIdleStopSysctl, "I", "NativeGopDisplay VBL idle-stop override (0 always-on, 1 stop when idle)");
        initOid(gVblZeroClientOid, "native_gop_display_vbl_zero_client",
                static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
                vblZeroClientSysctl, "I", "NativeGopDisplay stop VBL after idle grace even if kVsyncClients stays linked (0/1)");
        initOid(gVblStatsOid, "native_gop_display_vbl_stats",
                static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
                vblStatsSysctl, "A", "NativeGopDisplay VBL source, mode, client, and lifetime fire/stop counters");
        initOid(gVerifySwapStatsOid, "native_gop_verify_swap_stats",
                static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
                verifySwapStatsSysctl, "A", "NativeGopDisplay verify_swap acceptance and per-reason refusal counters");
        initOid(gDeferRelbufOid, "native_gop_defer_relbuf",
                static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
                deferRelbufSysctl, "I", "NativeGopDisplay defer relbuf until next DPU flip latch (0/1)");
        __atomic_store_n(&gRefreshSysctlDisplay, this, __ATOMIC_RELEASE);
        initOid(gRefreshHzOid, "native_gop_refresh_hz",
                static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2),
                refreshHzSysctl, "I", "NativeGopDisplay active refresh rate in Hz (read always, root writes 60|120[|144])");
        fVblSysctlsRegistered = true;
        GOPLOG("VBL idle policy: mode=%u idle_stop=%u (flip=%u) zero_client=%u defer_relbuf=%u note_vbl=%u hwscale=%u; "
               "sysctls machdep.native_gop_display_vbl_{idle_stop,zero_client,stats} machdep.native_gop_defer_relbuf "
               "machdep.native_gop_refresh_hz=%u (%s)\n",
               fVblMode, goprefresh::resolveIdleStop(fFlipMode, fVblIdleStop, fVblIdleStopOverride) ? 1u : 0u,
               fFlipMode ? 1u : 0u, fVblZeroClientMode,
               __atomic_load_n(&fDeferRelbuf, __ATOMIC_ACQUIRE),
               (fRefreshContract && fNoteVblWanted && (&iomfbNoteVBL != nullptr)) ? 1u : 0u,
               static_cast<unsigned>(fHwScaleMode), fRefreshHz,
               fDynRefresh ? (fAllow144Hz ? "dynamic 60|120|144 async" : "dynamic 60|120 async") : "read-only fixed");
    }
    GOPLOG("started, display %ux%u at %u Hz, %ux%u mm, %s copies, thumbnail %s%u s (at most %u, 0: no limit)\n",
          display_width(), display_height(), fRefreshHz, fWidthMM, fHeightMM, fRefreshPolicy ? "with refresh" : "no refresh",
          fThumbPeriod ? "every " : "off: ", fThumbPeriod, fThumbLimit);
    return true;
}

void NativeGopDisplay::stop(IOService *provider)
{
    GOPLOG("stop\n");
    __atomic_store_n(&sDisplays[displaySlot()], nullptr, __ATOMIC_RELEASE);
    if (!fExternal)
        __atomic_store_n(&gRefreshSysctlDisplay, nullptr, __ATOMIC_RELEASE);
    if (fVblSysctlsRegistered) {
        sysctl_unregister_oid(&gRefreshHzOid);   // drains active sysctl handlers before tearing down async state
        sysctl_unregister_oid(&gDeferRelbufOid);
        sysctl_unregister_oid(&gVerifySwapStatsOid);
        sysctl_unregister_oid(&gVblStatsOid);
        sysctl_unregister_oid(&gVblZeroClientOid);
        sysctl_unregister_oid(&gVblIdleStopOid);
        fVblSysctlsRegistered = false;
    }
    __atomic_store_n(&fDpuStopping, true, __ATOMIC_RELEASE);
    if (fDpuSwitchLock) {
        IOLockLock(fDpuSwitchLock);
        fAsyncRefresh.beginStop();
        if (fDpuRefreshCall)
            thread_call_cancel(fDpuRefreshCall);
        IOLockUnlock(fDpuSwitchLock);
    }
    if (__atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE) != gopfence::Unavailable) {
        sysctl_unregister_oid(&fGpuFencePollOid);
        __atomic_store_n(&fGpuFencePollMode, gopfence::Unavailable, __ATOMIC_RELEASE);
    }
    if (fShotRegistered) {
        sysctl_unregister_oid(&fShotOid);   // drains active handlers before the boot mapping is released
        fShotRegistered = false;
    }
    if (!fExternal)
        unregisterUbwcScanoutSysctl();
    if (fCopyThreadsSysctl) {
        unregisterNativeGopCopyThreadsSysctl();
        fCopyThreadsSysctl = false;
    }
    if (fTrace == &gDisplayTrace && gDisplayTraceRegistered) {
        sysctl_unregister_oid(&gDisplayTraceOids[1]);
        sysctl_unregister_oid(&gDisplayTraceOids[0]);
        gDisplayTraceRegistered = false;
        __atomic_store_n(&fTrace, &gDisplayTraceIdle, __ATOMIC_SEQ_CST);
        if (!erhaiTraceDrain(&gDisplayTrace, 1000u))
            GOPLOG("trace stop: writers still active after 1 ms\n");
    }
    IOMobileFramebufferLegacy::stop(provider);
    stopCopies();
    if (fInFlight) {
        InFlightQueue::Entry e;
        while (fInFlight->popDone(UINT64_MAX, &e)) {
            at<IOMFBSwapIORequest *>(this, kCurrentSwap) = e.swap;
            swap_complete_gated();
            finishSwap(e.id);
        }
        __atomic_store_n(&fInFlightCount, 0u, __ATOMIC_RELEASE);
        IOFree(fInFlight, sizeof(InFlightQueue));
        fInFlight = nullptr;
    }
    flushScanoutSwap(mach_absolute_time());
    stopSwapWaiters();
    IOCommandGate *gateRef = nullptr;
    thread_call_t refreshCall = nullptr;
    if (fDpuSwitchLock) {
        IOLockLock(fDpuSwitchLock);
        gateRef = fDpuGateRef;
        fDpuGateRef = nullptr;
        refreshCall = fDpuRefreshCall;
        fDpuRefreshCall = nullptr;
        IOLockUnlock(fDpuSwitchLock);
    } else {
        refreshCall = fDpuRefreshCall;
        fDpuRefreshCall = nullptr;
    }
    if (refreshCall) {
        thread_call_cancel_wait(refreshCall);
        thread_call_free(refreshCall);
    }
    if (fDpuSwitchLock) {
        IOLockFree(fDpuSwitchLock);
        fDpuSwitchLock = nullptr;
    }
    OSSafeReleaseNULL(gateRef);
    if (fPacing) {
        IOFree(fPacing, sizeof(PacingAux));
        fPacing = nullptr;
    }
    fPointerInput.finish();
    releaseSurfaceMaps();
    if (fTables)
        IOFree(fTables, sizeof(gopcompose::Tables));
    if (fRow)
        IOFree(fRow, fRowBytes);
    if (fLine)
        IOFree(fLine, fVideo.v_width * 4);
    if (fOverlayRow)
        IOFree(fOverlayRow, fVideo.v_width * 4);
    for (IOBufferMemoryDescriptor *&buffer : fPointers)
        OSSafeReleaseNULL(buffer);
    if (fPointerScratch) {
        IOFree(fPointerScratch, fPointerScratchBytes);
        fPointerScratch = nullptr;
        fPointerScratchBytes = 0;
    }
    fPointerCache.invalidate();
    fTables = nullptr;
    fRow = nullptr;
    fLine = nullptr;
    fOverlayRow = nullptr;
    if (fThumbLuma)
        IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
    if (fThumbCount)
        IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    fThumbLuma = fThumbCount = nullptr;
    for (const void *&surface : fPipe.layers.surface) {   // the layers' references
        if (surface)
            reinterpret_cast<const OSObject *>(surface)->release();
        surface = nullptr;
    }
    OSSafeReleaseNULL(fScanoutMap);
    OSSafeReleaseNULL(fRamSurface);
    fScanout = nullptr;
    OSSafeReleaseNULL(fPlugTimer);
    OSSafeReleaseNULL(fRelatchTimer);
    OSSafeReleaseNULL(fGpu);
    OSSafeReleaseNULL(fGpuFrameSymbol);
    OSSafeReleaseNULL(fGpuFrameAliasSymbol);
    OSSafeReleaseNULL(fGpuFenceSymbol);
    OSSafeReleaseNULL(fGpuHoldSymbol);
    OSSafeReleaseNULL(fGpuSurfaceFencesSymbol);
    OSSafeReleaseNULL(fGpuScanoutClaimSymbol);
    OSSafeReleaseNULL(fGpuDeadlineSymbol);
    OSSafeReleaseNULL(fGpuTimeoutSymbol);
    OSSafeReleaseNULL(fGpuUbwcSymbol);
    OSSafeReleaseNULL(fDpu);
    OSSafeReleaseNULL(fDpuFlipSymbol);
    OSSafeReleaseNULL(fDpuVsyncSymbol);
    OSSafeReleaseNULL(fVsyncEvent);
    OSSafeReleaseNULL(fJobDone);
    OSSafeReleaseNULL(fDpuSlices);
    OSSafeReleaseNULL(fBacklight);   // family gate and copy worker drained above
    OSSafeReleaseNULL(fDpuSwapSymbol);
}

// Called by IOMobileFramebufferLegacy::start before it creates the default surface and registers the service (it tests bit 0).
bool NativeGopDisplay::start_hardware()
{
    if (!createDisplayAttributes())
        return false;
    GOPLOG("%sdisplay attributes published (%u %lux%lu timing%s, active %u Hz [id %u], 144Hz %s, 8-bit SDR sRGB)\n",
           fDpuModeHz ? "M3: " : "", fModeTable.count, fVideo.v_width, fVideo.v_height,
           fModeTable.count == 1 ? "" : "s", fRefreshHz, fTimingID, fAllow144Hz ? "opt-in" : "gated");
    if (!fExternal) {
        fDpuRefreshGate = IOCommandGate::commandGate(this);
        if (!fDpuRefreshGate || getWorkLoop()->addEventSource(fDpuRefreshGate) != kIOReturnSuccess) {
            GOPLOG("Failed to create async DPU refresh gate; dynamic refresh locked\n");
            OSSafeReleaseNULL(fDpuRefreshGate);
            fModeSwitchLocked = true;
        } else {
            fDpuRefreshGate->enable();
        }
        if (fDpuSwitchLock) {
            IOLockLock(fDpuSwitchLock);
            if (fDpuRefreshGate) {
                fDpuRefreshGate->retain();
                fDpuGateRef = fDpuRefreshGate;
            }
            fAsyncRefresh.init(fRefreshHz, fDynRefresh, fModeSwitchLocked, fAllow144Hz);
            IOLockUnlock(fDpuSwitchLock);
        }
        __atomic_store_n(&fActiveRefreshHzAtomic, fRefreshHz, __ATOMIC_RELEASE);
    }
    fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
    if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {   // the work loop of the family's command gate
        GOPLOG("Failed to create VBL timer\n");
        OSSafeReleaseNULL(fVBL);
        return false;
    }
    // The completions of the swaps that wait for the copy thread, on the same work loop.
    fJobDone = IOInterruptEventSource::interruptEventSource(this, jobDoneAction);
    if (!fJobDone || getWorkLoop()->addEventSource(fJobDone) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fJobDone);
        fFlipMode = false;
        fDpuPanel = false;
        fDefer = gopcompose::kDeferNever;
        GOPLOG("no work-loop source for the deferred completions: every swap completes at once, flip mode off\n");
    }
    if (!fExternal) {
        fVsyncEvent = IOInterruptEventSource::interruptEventSource(this, vsyncAction);
        if (!fVsyncEvent || getWorkLoop()->addEventSource(fVsyncEvent) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fVsyncEvent);
            GOPLOG("no work-loop source for hardware vsync ticks: keeping software timer\n");
        }
        if (fPacing && fPacing->relatch.mode != goprelatch::Mode::Off) {
            fRelatchTimer = IOTimerEventSource::timerEventSource(this, relatchFired);
            if (!fRelatchTimer || getWorkLoop()->addEventSource(fRelatchTimer) != kIOReturnSuccess) {
                OSSafeReleaseNULL(fRelatchTimer);
                fPacing->relatch.mode = goprelatch::Mode::Off;
                GOPLOG("no relatch timer: disabling late GPU fence relatch\n");
            } else {
                fRelatchTimer->enable();
            }
        }
    }
    if (fExternal) {   // D6: the plug schedule's timer, on the same work loop
        fPlugTimer = IOTimerEventSource::timerEventSource(this, plugFired);
        if (!fPlugTimer || getWorkLoop()->addEventSource(fPlugTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fPlugTimer);
            GOPLOG("no plug timer: the second display stays as it starts\n");
        }
    }
    fVBL->enable();
    if (IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(waitLock);
        fSwapWaitStopping = false;
        IOLockUnlock(waitLock);
    }
    at<uint8_t>(this, kHardwareStarted) = 1;
    PMinit();
    getPlatform()->PMRegisterDevice(getProvider(), this);   // the provider is no power-managed AppleARMIODevice here
    registerPowerDriver(this, gPowerStates, 2);
    if (fExternal) {   // D6: disconnected (or connected with piano-dp-fake-boot=1) until the schedule's first step
        fPlugged = fFake.atBoot;
        hotPlug_notify(fPlugged ? 1 : 0);
        const pianodp::PlugStep first = pianodp::plugStep(fFake, 0);
        if (fPlugTimer && first.valid)
            fPlugTimer->setTimeoutMS(first.atS * 1000);
        if (first.valid)
            GOPLOG("hardware started (VBL timer %u Hz while connected, power states registered, hot plug %u; %s in %u s)\n", fRefreshHz,
                   fPlugged ? 1u : 0u, first.connect ? "plugged" : "unplugged", first.atS);
        else
            GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug %u; no change scheduled)\n", fRefreshHz,
                   fPlugged ? 1u : 0u);
        return true;
    }
    // The panel is always there: report it plugged in (the digital out state IOMobileFramebufferGetDigitalOutState answers). Unplugged
    // (0), WindowServer kept the display disabled and composited a virtual one as the main display.
#if NATIVE_GOP_IOMFB_ABI == 2
    setProperty("SupportRelbufInfoCb", 1ULL, 32);
    hotPlug_notify(1);
    GOPLOG("hardware started (VBL %u Hz, SupportRelbufInfoCb=1, power states registered, hot plug 1)\n", fRefreshHz);
#else
    hotPlug_notify(1);
    GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug 1)\n", fRefreshHz);
#endif
    return true;
}

IOReturn NativeGopDisplay::stop_hardware_gated()
{
    __atomic_store_n(&fDpuStopping, true, __ATOMIC_RELEASE);
    IOCommandGate *gateRef = nullptr;
    if (fDpuSwitchLock) {
        IOLockLock(fDpuSwitchLock);
        fAsyncRefresh.beginStop();
        gateRef = fDpuGateRef;
        fDpuGateRef = nullptr;
        IOLockUnlock(fDpuSwitchLock);
    }
    OSSafeReleaseNULL(gateRef);
    if (fDpuRefreshCall)
        thread_call_cancel(fDpuRefreshCall);   // non-blocking inside WorkLoop; stop() runs thread_call_cancel_wait()
    if (fDpuRefreshGate) {
        fDpuRefreshGate->disable();
        getWorkLoop()->removeEventSource(fDpuRefreshGate);
        OSSafeReleaseNULL(fDpuRefreshGate);
    }
    if (fVBL) {
        fVBL->cancelTimeout();
        getWorkLoop()->removeEventSource(fVBL);
        OSSafeReleaseNULL(fVBL);
    }
    if (fRelatchTimer) {
        if (fPacing)
            fPacing->relatch.cancel();
        fRelatchTimer->cancelTimeout();
        getWorkLoop()->removeEventSource(fRelatchTimer);
        OSSafeReleaseNULL(fRelatchTimer);
    }
    if (fJobDone)   // released in stop(), once the copy thread (which fires it) has ended
        getWorkLoop()->removeEventSource(fJobDone);
    if (fVsyncEvent) {
        dpuVsyncDisable();
        if (fPacing)
            fPacing->periodTracker.reset();
        fVblClientGate.reset();
        fVblIdleHysteresis.reset();
        __atomic_store_n(&fVblGraceLeftLast, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&fVblSourceLast, static_cast<uint32_t>(goprefresh::VblSource::Stopped), __ATOMIC_RELEASE);
        __atomic_store_n(&fCalibratedPeriodAbs, 0ull, __ATOMIC_RELEASE);
        fLastVsyncNotifyAbs = 0;
        if (fDpuVsyncRegistered) {
            if (IOService *dpu = lookupDpuForVsync(false)) {
                PianoDpuVsyncRequest req{};
                req.size = sizeof(req);
                req.version = kPianoDpuVsyncVersion;
                req.op = kPianoDpuVsyncRegister;
                dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr);
            }
            fDpuVsyncRegistered = false;
        }
        getWorkLoop()->removeEventSource(fVsyncEvent);
    }
    if (fPlugTimer) {   // released in stop()
        fPlugTimer->cancelTimeout();
        getWorkLoop()->removeEventSource(fPlugTimer);
    }
    if (IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(waitLock);
        fSwapWaitStopping = true;
        if (fPacing && fSwapWaitActive != 0)
            thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
        IOLockUnlock(waitLock);
    }
    return kIOReturnSuccess;
}

// D6: the second display's frame store, RAM only this kext writes (its copies and thumbnails) and nothing scans out.
bool NativeGopDisplay::setupRamSurface()
{
    memset(&fVideo, 0, sizeof(fVideo));
    fVideo.v_width = fFake.width;
    fVideo.v_height = fFake.height;
    fVideo.v_rowBytes = fFake.width * 4;
    fVideo.v_depth = 32;
    fVideoPhys = 0;
    const uint64_t bytes = static_cast<uint64_t>(fVideo.v_rowBytes) * fVideo.v_height;
    fRamSurface = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, 4096);
    fScanout = fRamSurface ? static_cast<uint8_t *>(fRamSurface->getBytesNoCopy()) : nullptr;
    if (!fScanout) {
        OSSafeReleaseNULL(fRamSurface);
        GOPLOG("no RAM surface of %llu bytes\n", bytes);
        return false;
    }
    GOPLOG("RAM surface %lux%lu row %lu (%llu bytes): frames are copied there and never scanned out\n", fVideo.v_width,
           fVideo.v_height, fVideo.v_rowBytes, bytes);
    return true;
}

// D6, on the work loop: the plug schedule's next step (hot plug 1 or 0), then the timer for the one after it.
void NativeGopDisplay::plugFired(OSObject *owner, IOTimerEventSource *timer)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    const pianodp::PlugStep step = pianodp::plugStep(display->fFake, display->fPlugStep);
    if (!step.valid)
        return;
    display->fPlugStep++;
    display->fPlugged = step.connect;
    display->hotPlug_notify(step.connect ? 1 : 0);
    const pianodp::PlugStep next = pianodp::plugStep(display->fFake, display->fPlugStep);
    IOLog("NativeGopDisplay-ext: hot plug %u, %u s after the start (piano-dp-fake: connection %u of %u)%s\n", step.connect ? 1u : 0u,
          step.atS, step.plugNumber, display->fFake.cycles, next.valid ? "" : "; the schedule is done");
    if (next.valid)
        timer->setTimeoutMS((next.atS - step.atS) * 1000);
    if (step.connect)
        display->swap_begin_gated();   // the VBL ticks again (they stop while disconnected)
}

void NativeGopDisplay::emitNoteVbl_gated()
{
    const uint32_t tickHz = fRefreshHz ? fRefreshHz : 60u;
    uint64_t measuredNs = 0;
    if (fPeriodEstEnabled && fPacing && fPacing->periodTracker.periodAbs != 0)
        absolutetime_to_nanoseconds(fPacing->periodTracker.periodAbs, &measuredNs);
    const uint32_t vblPeriodNs = goppacing::clampedVblPeriodNs(measuredNs, tickHz);
    const bool stopping = __atomic_load_n(&fDpuStopping, __ATOMIC_ACQUIRE);
    const bool noteEnabled = fRefreshContract && fNoteVblWanted && (&iomfbNoteVBL != nullptr);
    if (goppacing::shouldEmitNoteVbl(noteEnabled, fDisplayOn, fPowerPublish.isPublishedOff(),
                                     fVblStopped, fVblIdle, stopping)) {
        iomfbNoteVBL(this, vblPeriodNs);
        __atomic_fetch_add(&fNoteVblCalls, 1u, __ATOMIC_RELAXED);
    }
}

void NativeGopDisplay::vblFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    uint64_t now = mach_absolute_time(), late = 0;
    if (display->fRefreshContract && goprefresh::staleVblPending(display->fVBLDue, now)) {
        if (display->fVBL)
            display->fVBL->wakeAtTime(display->fVBLDue);
        return;
    }
    display->fTickRuns++;
    __atomic_fetch_add(&display->fVblSwFiresTotal, 1ull, __ATOMIC_RELAXED);
    if (display->fVBLDue && now > display->fVBLDue)
        absolutetime_to_nanoseconds(now - display->fVBLDue, &late);
    if (late > 20000000) {
        display->fVBLLate++;
        if (late > display->fVBLLateMaxNs)
            display->fVBLLateMaxNs = late;
    }
    if (!display->fExternal && !display->fHwVsyncLive) {
        const uint32_t tickHz = display->fRefreshHz ? display->fRefreshHz : 60u;
        uint64_t nominalPeriod = 0;
        nanoseconds_to_absolutetime(goprefresh::periodNs(tickHz), &nominalPeriod);
        if (display->fPeriodEstEnabled && display->fPacing && display->fPrevVblTs && now > display->fPrevVblTs &&
            display->fPacing->periodTracker.observe(now, display->fPrevVblTs, nominalPeriod))
            __atomic_store_n(&display->fCalibratedPeriodAbs, display->fPacing->periodTracker.periodAbs, __ATOMIC_RELEASE);
        display->fPrevVblTs = now;
        display->emitNoteVbl_gated();
        display->dispatchVsyncNotify(now, display->effectivePeriodAbs());
    }
    if (display->fExternal || !display->fHwVsyncLive)
        display->recordVblankEdge(now, display->fTickRuns);
    if (display->fPacing)
        display->fPacing->relatch.onTick();
    if (display->fRelatchTimer)
        display->fRelatchTimer->cancelTimeout();
    display->fInVblTick = true;
    display->swap_begin_gated();
    display->fInVblTick = false;
}

void NativeGopDisplay::relatchFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (!display->fPacing || !display->fPacing->relatch.pending || !display->fRelatchTimer)
        return;
    goprelatch::Relatch &relatch = display->fPacing->relatch;
    if (display->gpuFrameActive() || (display->fDpuPanel && display->fPowerPublish.isPublishedOff())) {
        relatch.cancel();
        display->fRelatchTimer->cancelTimeout();
        return;
    }
    const uint64_t nowAbs = mach_absolute_time();
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(display, kSwapQueueFirst);
    if (!swap) {
        (void)relatch.check(nullptr, 0u, false, nowAbs);
        return;
    }
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    const uint8_t mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1u);
    IOSurface *s0 = (mask & 1u) ? at<IOSurface *>(swap, kSwapMainSurface) : nullptr;
    IOSurface *s1 = (display->fCursorMode && (mask & 2u)) ? at<IOSurface *>(swap, kSwapMainSurface + 8u) : nullptr;
    IOSurface *s2 = (display->fMultiLayerMode && (mask & 4u)) ? at<IOSurface *>(swap, kSwapMainSurface + 16u) : nullptr;
    uint32_t surfIssued = 0, surfRetired = 0, surfStatus = 0;
    const bool ok = (s0 || s1 || s2) && display->querySurfaceFences(s0, s1, s2, &surfIssued, &surfRetired, &surfStatus);
    const bool writersBusy = ok && static_cast<int32_t>(surfRetired - surfIssued) < 0;
    const goprelatch::Outcome out = relatch.check(swap, swapID, writersBusy, nowAbs);
    if (out == goprelatch::Outcome::Wait) {
        if (relatch.open || relatch.mode == goprelatch::Mode::MeasureOnly)
            display->fRelatchTimer->wakeAtTime(relatch.nextPollAbs(nowAbs));
        return;
    }
    if (out == goprelatch::Outcome::Go) {
        if (display->fInFlight && display->fInFlight->full()) {
            relatch.gatedOut();
            if (relatch.open)
                display->fRelatchTimer->wakeAtTime(relatch.nextPollAbs(nowAbs));
            return;
        }
        const uint64_t row0 = relatch.row0Abs;
        display->fInRelatchGo = true;
        display->swap_begin_gated();
        display->fInRelatchGo = false;
        const bool took = at<IOMFBSwapIORequest *>(display, kSwapQueueFirst) != swap;
        const bool overtook = row0 != 0 && mach_absolute_time() >= row0;
        relatch.copied(took, nowAbs, overtook);
    }
}

// AppleParavirtDisplay::clean_queue_gated: whether a queued swap is ready to be programmed.
bool NativeGopDisplay::clean_queue_gated()
{
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) || fEarlyScreenHeld || !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst))
        return false;
    uint32_t queued[32];
    unsigned count = 0;
    for (IOMFBSwapIORequest *it = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst); it && count < 32;
         it = at<IOMFBSwapIORequest *>(it, kSwapNext))
        queued[count++] = at<uint32_t>(it, kSwapID);
    const bool obsolete = dropObsoleteSwaps_gated();
    if (!obsolete) {
        dropNoOpSwaps_gated();
        dropAbortedSwaps_gated(false);
        dropDummySwaps_gated();
    }
    for (unsigned i = 0; i < count; ++i) {
        bool kept = false;
        for (IOMFBSwapIORequest *it = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst); it && !kept;
             it = at<IOMFBSwapIORequest *>(it, kSwapNext))
            kept = at<uint32_t>(it, kSwapID) == queued[i];
        if (!kept)
            finishSwap(queued[i]);
    }
    return !obsolete && at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr;
}

// AppleParavirtDisplay::swap_begin_gated: the family calls it when a swap is submitted, the VBL timer every refresh.
IOReturn NativeGopDisplay::swap_begin_gated()
{
    if (!fVBL)
        return kIOReturnNotReady;
    fVBL->cancelTimeout();
    if (fDpuPanel && fPowerPublish.isPublishedOff()) {
        if (!fVblStopped)
            __atomic_fetch_add(&fVblDarkStopsTotal, 1ull, __ATOMIC_RELAXED);
        fVblStopped = true;
        fVblClientGate.reset();
        fVblIdleHysteresis.reset();
        __atomic_store_n(&fVblGraceLeftLast, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&fVblSourceLast, static_cast<uint32_t>(goprefresh::VblSource::Stopped), __ATOMIC_RELEASE);
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    drainSwapBrightness();
    if (fEarlyDone) {
        fEarlyDone->setMode(__atomic_load_n(&gEarlyDoneMode, __ATOMIC_ACQUIRE));
        fEarlyDone->period = goprefresh::periodNs(fRefreshHz);
    }
    uint64_t earlyNowNs = 0;
    const bool wasEarlyHeld = fEarlyScreenHeld;
    if (fEarlyDone) {
        absolutetime_to_nanoseconds(mach_absolute_time(), &earlyNowNs);
        if (fInVblTick) {
            fEarlyScreenHeld = false;
        } else if (IOMFBSwapIORequest *first = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
            if (at<uint32_t>(first, kSwapLayers) & 1u)
                fEarlyDone->onArrival(earlyNowNs, at<IOMFBSwapIORequest *>(first, kSwapNext) == nullptr);
        }
    }
    uint64_t frames = fFrames;
    bool timedHeld = false;
    bool relatchHeld = false;
    while (fInFlight && !fInFlight->full() && clean_queue_gated()) {
        IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        if (swapNotDue(swap)) {
            timedHeld = true;
            break;
        }
        const uint32_t swapID = at<uint32_t>(swap, kSwapID);
        bool relatchJustCleared = false;
        uint64_t relatchGoNow = 0;
        uint64_t relatchGoRow0 = 0;
        if (!fExternal && fSurfaceSync && !gpuFrameActive() && fPacing && fPacing->relatch.mode != goprelatch::Mode::Off && !fInRelatchGo) {
            goprelatch::Relatch &relatch = fPacing->relatch;
            const uint64_t nowAbs = mach_absolute_time();
            if (relatch.pending && (relatch.head != swap || relatch.headId != swapID)) {
                (void)relatch.check(swap, swapID, true, nowAbs);
                if (fRelatchTimer)
                    fRelatchTimer->cancelTimeout();
            }
            if (relatch.pending && !relatch.open) {
                relatchHeld = true;
                break;
            }
            const uint8_t mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1u);
            IOSurface *s0 = (mask & 1u) ? at<IOSurface *>(swap, kSwapMainSurface) : nullptr;
            IOSurface *s1 = (fCursorMode && (mask & 2u)) ? at<IOSurface *>(swap, kSwapMainSurface + 8u) : nullptr;
            IOSurface *s2 = (fMultiLayerMode && (mask & 4u)) ? at<IOSurface *>(swap, kSwapMainSurface + 16u) : nullptr;
            uint32_t surfIssued = 0, surfRetired = 0, surfStatus = 0;
            if ((s0 || s1 || s2) && querySurfaceFences(s0, s1, s2, &surfIssued, &surfRetired, &surfStatus)) {
                const bool busy = static_cast<int32_t>(surfRetired - surfIssued) < 0;
                const uint64_t periodAbs = effectivePeriodAbs();
                uint64_t nextRow0Abs = 0;
                if (fHwVsyncLive && periodAbs) {
                    const uint64_t anchor = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
                    nextRow0Abs = (anchor && nowAbs >= anchor)
                                      ? (anchor + ((nowAbs - anchor) / periodAbs + 1u) * periodAbs)
                                      : (nowAbs + periodAbs);
                } else if (fVBLDue > nowAbs) {
                    nextRow0Abs = fVBLDue;
                } else if (periodAbs) {
                    nextRow0Abs = nowAbs + periodAbs;
                }
                if (busy) {
                    if (relatch.pending) {
                        const goprelatch::Outcome out = relatch.check(swap, swapID, true, nowAbs);
                        if (out == goprelatch::Outcome::Wait && fRelatchTimer &&
                            (relatch.open || relatch.mode == goprelatch::Mode::MeasureOnly))
                            fRelatchTimer->wakeAtTime(relatch.nextPollAbs(nowAbs));
                        relatchHeld = true;
                        break;
                    }
                    if (relatch.canArm(nowAbs, nextRow0Abs)) {
                        relatch.arm(swap, swapID, nextRow0Abs, nowAbs);
                        if (fRelatchTimer)
                            fRelatchTimer->wakeAtTime(relatch.nextPollAbs(nowAbs));
                        armGpuFenceDeadline(surfIssued, true);
                        relatchHeld = true;
                        break;
                    }
                } else if (relatch.pending) {
                    const goprelatch::Outcome out = relatch.check(swap, swapID, false, nowAbs);
                    if (fRelatchTimer)
                        fRelatchTimer->cancelTimeout();
                    if (out == goprelatch::Outcome::Go) {
                        relatchJustCleared = true;
                        relatchGoNow = nowAbs;
                        relatchGoRow0 = relatch.row0Abs;
                    }
                }
            }
        }
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = swap;
        iomfbUpdateSwapInfoState(this, swap, 2);
        IOMFBSwapIORequest *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
        IOMFBSwapIORequest **prev = at<IOMFBSwapIORequest **>(swap, kSwapPrev);
        if (next)
            at<IOMFBSwapIORequest **>(next, kSwapPrev) = prev;
        else
            at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = prev;
        *prev = next;
        const bool dropped = (at<uint32_t>(swap, kSwapDropReasons) & ~8u) != 0;
        if (!dropped) {
            const uint32_t prevInFlight = fInFlight->count;
            program_hardware_gated();
            if (!at<IOMFBSwapIORequest *>(this, kCurrentSwap) && fInFlight->count == prevInFlight)
                finishSwap(swapID);
        } else {
            dropSwap_gated(swap, false);
            finishSwap(swapID);
            fDropped++;
        }
        if (relatchJustCleared && fPacing)
            fPacing->relatch.copied(!dropped, relatchGoNow, !dropped && relatchGoRow0 != 0 && mach_absolute_time() >= relatchGoRow0);
    }
    reconcileIdle_gated();
    // The refresh countdown of the frame on screen (none while a swap waits for the copy thread; the copy thread skips the ones a
    // fence-covered frame does not need, GopCompose.h refreshNeeded).
    Job refresh;
    if (fFrames == frames && fRefreshPolicy && fPipe.refreshJob(&refresh))
        queueRefresh(refresh);
    // A swap's job left undrawn (its GPU fence had not passed): the whole panel again from the current state, once the GPU is done.
    if (__atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE) && fPipe.retryJob(true, &refresh)) {
        fRetries++;
        queueRefresh(refresh);
    }
    // A thumbnail that is due while no new frame comes: one refresh of the frame on screen takes it.
    if (fThumbPeriod && fThumbNext && !fThumbRequested && mach_absolute_time() >= fThumbNext && fPipe.forcedRefreshJob(&refresh)) {
        fThumbRequested = true;
        queueRefresh(refresh);
    }
    if (!timedHeld && !relatchHeld) {
        switch (gopcompose::queueTick(at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr,
                                      fInFlight && fInFlight->full())) {
        case gopcompose::QueueTick::Behind:
            fBehind++;
            if (!fExternal && fGpuFences && !gpuFrameActive()) {
                uint32_t qFence = 0, qRetired = 0;
                if (gpuFence(&qFence, &qRetired) && static_cast<int32_t>(qRetired - qFence) < 0)
                    armGpuFenceDeadline(qFence);
            }
            break;
        case gopcompose::QueueTick::Stalled:
            fStalled++;
            break;
        case gopcompose::QueueTick::Idle:
            break;
        }
    }
    if (fEarlyDone && fInVblTick) {
        const bool hadFrame = wasEarlyHeld || at<IOMFBSwapIORequest *>(this, kCurrentSwap) != nullptr;
        const bool served = (fFrames != frames) || (at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr);
        fEarlyDone->onTick(earlyNowNs, hadFrame, served);
    }
    // About every 10 s while swaps arrive (by the clock since 2026-11-12: the tick stops while nothing moves, so counting its calls no
    // longer measures time; a period that spans such a stop is longer, and its length is logged).
    fTicks++;
    const uint64_t reportNow = mach_absolute_time();
    uint64_t tenSeconds = 0;
    nanoseconds_to_absolutetime(10000000000ull, &tenSeconds);
    if (!fReportNext) {
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
    }
    if (reportNow >= fReportNext && fSubmitted + fFrames + fDropped + fStalled != fReported) {
        fReported = fSubmitted + fFrames + fDropped + fStalled;
        uint64_t periodNs = 0;
        absolutetime_to_nanoseconds(reportNow - fReportStart, &periodNs);
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
        GOPSTATUS("period %llu ms: %llu VBL ticks, %llu times the tick stopped while nothing moved%s\n", periodNs / 1000000, fTickRuns,
              fIdleStops, fVblIdleStop || fFlipMode ? "" : " (native-gop-display-vbl < 2: it runs while the display is on)");
        fTickRuns = fIdleStops = 0;
        if (fDamageMode) {
            const uint64_t damageFrames = fDamageCopies + fDamageNothing + fWholeNoRegion + fWholeUncovered + fWholePeriodic + fWholeOther;
            GOPSTATUS("damage: %llu of %llu frames from their dirty regions, mean %llu.%llu%% of the panel, %llu us mean, %llu us max "
                  "(%llu with nothing of the frame to draw, %llu refreshes of what was drawn); whole: %llu without a region, %llu not "
                  "fence-covered, %llu periodic, %llu other (first, after a flip or an undrawn frame, damage off); %llu of %llu new "
                  "frames named a region; audit %llu points, %llu differed%s\n",
                  fDamageCopies, damageFrames,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) / 10 : 0,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) % 10 : 0,
                  fDamageCopies ? fDamageNs / fDamageCopies / 1000 : 0, fDamageMaxNs / 1000, fDamageNothing, fDamageRefreshes,
                  fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther, fDirtyFrames, fPeriodFrames,
                  fAuditSamples, fAuditMismatches, fDamageAuditOff ? " (damage off for this boot)" : "");
            fDamageCopies = fDamageNs = fDamageMaxNs = fDamagePixels = fDamageNothing = fDamageRefreshes = 0;
            fWholeNoRegion = fWholeUncovered = fWholePeriodic = fWholeOther = fDirtyFrames = fPeriodFrames = 0;
            fAuditSamples = fAuditMismatches = 0;
        }
        GOPSTATUS("%llu swaps submitted, %llu shown, %llu dropped, %llu ticks stalled (current %p), last frame %llu.%llu%% "
              "non-black mean #%06llx centre #%06llx; %llu copies mean %llu us (prepare %llu read %llu convert %llu write %llu) max %llu us, "
              "%llu waits released (%llu timeouts)\n",
              fSubmitted, fFrames, fDropped, fStalled, at<IOMFBSwapIORequest *>(this, kCurrentSwap), fLastLitPerMille / 10,
              fLastLitPerMille % 10, fLastMean, fLastCenter,
              fCopies, fCopies ? fCopyNs / fCopies / 1000 : 0, fCopies ? fPrepareNs / fCopies / 1000 : 0,
              fCopies ? fReadNs / fCopies / 1000 : 0, fCopies ? fConvertNs / fCopies / 1000 : 0, fCopies ? fWriteNs / fCopies / 1000 : 0,
              fCopyMaxNs / 1000, fWaitReleased, fWaitTimeouts);
        uint64_t reportNs=0;
        absolutetime_to_nanoseconds(reportNow, &reportNs);
        const PianoGpuQualificationDisplay evidence={reportNs/1000,periodNs/1000,fSubmitted,fFrames,fDropped,fCopies,
            fCopies?fCopyNs/fCopies/1000:0,fCopyMaxNs/1000,fCopies?fPrepareNs/fCopies/1000:0,
            fCopies?fReadNs/fCopies/1000:0,fCopies?fConvertNs/fCopies/1000:0,fCopies?fWriteNs/fCopies/1000:0};
        qualificationDisplay(&evidence);
        if (fFrames != fFramesSelectedPublished) {
            fFramesSelectedPublished = fFrames;
            fFramesSelectedPublishedAbs = reportNow;
            setProperty("frames-selected", fFrames, 64);
        }
        const uint64_t shownNow = __atomic_load_n(&fPresented, __ATOMIC_ACQUIRE);
        if (shownNow > fPresentedPublished) {
            fPresentedPublished = shownNow;
            fFramesShownPublishedAbs = reportNow;
            setProperty("frames-shown", shownNow, 64);
            setProperty("frames-flipped", __atomic_load_n(&fPresentedFlips, __ATOMIC_ACQUIRE), 64);
            setProperty("frames-copied", __atomic_load_n(&fPresentedCopies, __ATOMIC_ACQUIRE), 64);
        }
        if (fCopiesSkipped)
            GOPSTATUS("%llu copies skipped for newer ones\n", fCopiesSkipped);
        GOPSTATUS("at most %llu frames in a second\n", fPeakFps);
        if (fFlipMode)
            GOPSTATUS("flip mode: %llu swaps flipped (no copy, no refresh copies; %llu '&BGA' plane 0, %llu ubwc, %llu hw-cursor [req %llu refused %llu]), %llu copied (PianoDpu refused "
                  "them, is not serving, or a cursor was on the panel: %llu); surface maps: %llu prepared read-only, %llu failed\n",
                  fFlips, fLosslessFlips, fUbwcFlips, fHwCursorFlips, fCursorFlipRequests, fHwCursorRefusals, fFlipCopies, fCursorForced,
                  fReadOnlyPrepares, fMapFailures);
        if (!fExternal && fPacing && (fPacing->presentFeedback.hwLatchCount || fPacing->presentFeedback.hwVsyncCount || fPacing->presentFeedback.softFallbackCount))
            GOPSTATUS("present feedback: hw-latch %llu hw-vsync %llu fallback %llu clamped %llu\n",
                      fPacing->presentFeedback.hwLatchCount, fPacing->presentFeedback.hwVsyncCount, fPacing->presentFeedback.softFallbackCount,
                      fPacing->presentFeedback.clampedCount);
        if (fCursorJobs)
            GOPSTATUS("cursor: %llu updates of its old and new rectangles, mean %llu us max %llu us, last at (%d, %d)\n", fCursorJobs,
                  fCursorNs / fCursorJobs / 1000, fCursorMaxNs / 1000, fCursorX, fCursorY);
        if (fDeferred || fBehind)
            GOPSTATUS("%llu swaps completed once the copy thread was done (native-gop-display-defer=%u), mean %llu us max %llu us after "
                  "they were programmed; %llu times a newer swap was queued behind the one waiting (not stalls)\n", fDeferred, fDefer,
                  fDeferred ? fDeferNs / fDeferred / 1000 : 0, fDeferMaxNs / 1000, fBehind);
        if (fRefreshSkipped)
            GOPSTATUS("%llu refresh copies not needed (their frame's fence wait saw the GPU done)\n", fRefreshSkipped);
        if (fUnfinishedJobs || fRetries || fRefreshAborts)
            GOPSTATUS("%llu jobs left undrawn (the GPU had not finished their frame within %u ms: the previous one stayed), %llu tick "
                  "retries, %llu refresh copies cut short by a swap\n", fUnfinishedJobs, fGpuFenceWaitMs, fRetries, fRefreshAborts);
        fUnfinishedJobs = fRetries = fRefreshAborts = 0;
        fCursorJobs = fCursorNs = fCursorMaxNs = fDeferred = fDeferNs = fDeferMaxNs = fBehind = 0;
        if (fFenceWaits)
            GOPSTATUS("%llu swaps from submit to programmed mean %llu us max %llu us\n", fFenceWaits,
                  fFenceWaitNs / fFenceWaits / 1000, fFenceWaitMaxNs / 1000);
        GOPSTATUS("scheduling: %llu copy wakeups over 20 ms (longest %llu ms), %llu VBL ticks over 20 ms late (latest by %llu ms)\n",
              fWakeLate, fWakeMaxNs / 1000000, fVBLLate, fVBLLateMaxNs / 1000000);
        if (fGpuWaitLog) {
            IOLockLock(fCopyLock);
            const auto t = fGpuTiming;
            fGpuTiming = {};
            IOLockUnlock(fCopyLock);
            const uint64_t wmCalls = fExternal ? 0ull : __atomic_load_n(&gHoldWmCalls, __ATOMIC_RELAXED);
            const uint64_t wmNz = fExternal ? 0ull : __atomic_load_n(&gHoldWmNonZero, __ATOMIC_RELAXED);
            const uint64_t wmFail = fExternal ? 0ull : __atomic_load_n(&gHoldWmFail, __ATOMIC_RELAXED);
            const int32_t wmErr = fExternal ? 0 : __atomic_load_n(&gHoldWmLastErr, __ATOMIC_RELAXED);
            DisplayHoldStats dh{};
            bool hasDh = false;
            IOService *gpu = fExternal ? nullptr : __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
            if (gpu && fGpuHoldSymbol) {
                hasDh = gpu->callPlatformFunction(fGpuHoldSymbol, false, reinterpret_cast<void *>(2), &dh, nullptr, nullptr) ==
                        kIOReturnSuccess;
            }
            if (t.waits || t.holds || wmCalls || (hasDh && (dh.req || dh.rej)))
                GOPLOG("GPU sync: %llu holds mean %llu us, %llu fence waits mean %llu us max %llu us, "
                       "%llu timeouts, %llu IRQ changes, %llu timer wakes, "
                       "wm %llu/%llu/%llu err=%#x, dh %s req=%llu ok=%llu rej=%llu last=%u uid=%u op=%u in=%u out=%u act=%u sync=%llu\n",
                       t.holds, t.holds ? t.holdNs / t.holds / 1000 : 0, t.waits,
                       t.waits ? t.waitNs / t.waits / 1000 : 0, t.maxNs / 1000, t.timeouts, t.irqChanges, t.timerWakes,
                       wmCalls, wmNz, wmFail, uint32_t(wmErr), hasDh ? "ok" : "na",
                       dh.req, dh.ok, dh.rej, dh.lastRej, dh.lastRejUid, dh.lastRejOp, dh.lastRejIn, dh.lastRejOut,
                       dh.active, dh.sync);
        }
        if (__atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE) != gopfence::Unavailable) {
            FencePollTiming samples[2];
            IOLockLock(fCopyLock);
            for (unsigned arm = 0; arm < 2; ++arm) {
                samples[arm] = fFencePollTiming[arm];
                fFencePollTiming[arm] = {};
            }
            IOLockUnlock(fCopyLock);
            for (unsigned arm = 0; arm < 2; ++arm) {
                const auto &s = samples[arm];
                if (s.waits)
                    GOPSTATUS("GPU fence poll %s: %llu waits, %llu sleeps, %llu us total sleep, %llu sleeps over 2 ms\n",
                           arm ? "deadline" : "legacy", s.waits, s.sleeps, s.sleepNs / 1000, s.lateSleeps);
            }
        }
        if (fCopyMode) {   // what the copy mode saved: refresh copies not made (at this period's mean copy time), the reads' cost
            const uint64_t mean = fCopies ? fCopyNs / fCopies : 0;
            GOPSTATUS("copy mode %#x: %llu refresh copies skipped (about %llu ms of copying saved, mean copy %llu us); "
                  "%llu cache invalidations mean %llu us%s\n", fCopyMode, fRefreshSkipped, fRefreshSkipped * mean / 1000000, mean / 1000,
                  fInvalidates, fInvalidates ? fInvalidateNs / fInvalidates / 1000 : 0,
                  fCachedMapRefused ? " (a cacheable mapping was refused: those surfaces read uncached)" : "");
            fInvalidates = fInvalidateNs = 0;
        }
        if (fCopyAB) {
            GOPSTATUS("copy A/B: uncached %llu copies, read mean %llu us, copy mean %llu us; cached %llu copies, read mean %llu us, "
                  "copy mean %llu us; %llu switches; next period %s\n", fAbReads[0], fAbReads[0] ? fAbReadNs[0] / fAbReads[0] / 1000 : 0,
                  fAbReads[0] ? fAbCopyNs[0] / fAbReads[0] / 1000 : 0, fAbReads[1], fAbReads[1] ? fAbReadNs[1] / fAbReads[1] / 1000 : 0,
                  fAbReads[1] ? fAbCopyNs[1] / fAbReads[1] / 1000 : 0, fAbSwitches,
                  (fCopyModeWanted & kCopyCachedRead) ? "uncached" : "cached");
            fAbReads[0] = fAbReads[1] = fAbReadNs[0] = fAbReadNs[1] = fAbCopyNs[0] = fAbCopyNs[1] = 0;
            __atomic_store_n(&fCopyModeWanted, fCopyModeWanted ^ kCopyCachedRead, __ATOMIC_RELEASE);
        }
        fRefreshSkipped = 0;
        fFenceWaits = fFenceWaitNs = fFenceWaitMaxNs = 0;
        fPeakFps = 0;
        fWakeLate = fWakeMaxNs = fVBLLate = fVBLLateMaxNs = 0;
        if (fEarlyDone) {
            char histLine[256];
            fEarlyDone->formatSummary(histLine, sizeof histLine, earlyNowNs, true);
            if (gFrameHistLock) {
                IOLockLock(gFrameHistLock);
                strlcpy(gFrameHistBuf, histLine, sizeof gFrameHistBuf);
                IOLockUnlock(gFrameHistLock);
            }
            if (fEarlyDone->arrivals || fEarlyDone->late || fEarlyDone->early) {
                char winLine[256];
                fEarlyDone->formatSummary(winLine, sizeof winLine, earlyNowNs, false);
                GOPSTATUS("frame-hist: %s\n", winLine);
            }
            char arrBuf[128], latBuf[64];
            const auto *a = fEarlyDone->totalArr;
            const auto *lt = fEarlyDone->totalLat;
            snprintf(arrBuf, sizeof arrBuf, "%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu",
                     (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                     (unsigned long long)a[3], (unsigned long long)a[4], (unsigned long long)a[5],
                     (unsigned long long)a[6], (unsigned long long)a[7], (unsigned long long)a[8]);
            snprintf(latBuf, sizeof latBuf, "%llu/%llu/%llu/%llu",
                     (unsigned long long)lt[0], (unsigned long long)lt[1],
                     (unsigned long long)lt[2], (unsigned long long)lt[3]);
            setProperty("gop-frame-arrival-hist", arrBuf);
            setProperty("gop-late-frame-hist", latBuf);
            setProperty("gop-early-done-mode", uint64_t(fEarlyDone->mode), 32);
            setProperty("gop-early-done-count", fEarlyDone->totalEarly, 64);
            setProperty("gop-late-frame-count", fEarlyDone->totalLate, 64);
            setProperty("gop-early-done-engages", fEarlyDone->totalEngages, 64);
            setProperty("gop-frame-arrivals", fEarlyDone->totalArrivals, 64);
            setProperty("gop-frame-ahead", fEarlyDone->totalAhead, 64);
            if (fPacing && (fSurfaceSync || fPacing->latchupBroken || fPacing->timedDeferred || fPacing->relatch.totalArmed)) {
                char syncBuf[160];
                snprintf(syncBuf, sizeof(syncBuf),
                         "elided=%llu targ=%llu holdEl=%llu holdNar=%llu fb=%llu latchup=%llu tdef=%llu rel=%llu/%llu/%llu/%llu",
                         (unsigned long long)__atomic_load_n(&fPacing->surfaceSyncElided, __ATOMIC_RELAXED),
                         (unsigned long long)__atomic_load_n(&fPacing->surfaceSyncTargeted, __ATOMIC_RELAXED),
                         (unsigned long long)__atomic_load_n(&fPacing->surfaceSyncHoldElided, __ATOMIC_RELAXED),
                         (unsigned long long)__atomic_load_n(&fPacing->surfaceSyncHoldNarrowed, __ATOMIC_RELAXED),
                         (unsigned long long)__atomic_load_n(&fPacing->surfaceSyncFallback, __ATOMIC_RELAXED),
                         (unsigned long long)fPacing->latchupBroken, (unsigned long long)fPacing->timedDeferred,
                         (unsigned long long)fPacing->relatch.totalArmed, (unsigned long long)fPacing->relatch.totalGo,
                         (unsigned long long)fPacing->relatch.totalLate, (unsigned long long)fPacing->relatch.totalOvt);
                setProperty("gop-scanout-sync", syncBuf);
                setProperty("gop-latchup-broken", fPacing->latchupBroken, 64);
                setProperty("gop-timed-deferred", fPacing->timedDeferred, 64);
                uint64_t calNs = 0;
                const uint64_t calAbs = __atomic_load_n(&fCalibratedPeriodAbs, __ATOMIC_ACQUIRE);
                if (calAbs)
                    absolutetime_to_nanoseconds(calAbs, &calNs);
                setProperty("gop-calibrated-period-ns", calNs, 64);
                fPacing->relatch.nextWindow();
            }
            fEarlyDone->nextWindow();
        }
        fCopies = fCopyNs = fCopyMaxNs = fPrepareNs = fReadNs = fConvertNs = fWriteNs = 0;
    }
    if (!fExternal) {
        const uint64_t shownNow = __atomic_load_n(&fPresented, __ATOMIC_ACQUIRE);
        if (shownNow > fPresentedPublished &&
            gopcompose::shouldPublishFrameProperty(shownNow, reportNow, fFramesShownPublishedAbs, fFramePropIntervalAbs)) {
            fPresentedPublished = shownNow;
            fFramesShownPublishedAbs = reportNow;
            setProperty("frames-shown", shownNow, 64);
            setProperty("frames-flipped", __atomic_load_n(&fPresentedFlips, __ATOMIC_ACQUIRE), 64);
            setProperty("frames-copied", __atomic_load_n(&fPresentedCopies, __ATOMIC_ACQUIRE), 64);
        }
    }
    const bool rawVsyncClients = !fExternal && vsyncClientsWanted();
    const bool queuedSwap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr;
    const bool waitingSwap = fInFlight && !fInFlight->empty();
    const bool unfinishedJob = __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE) != 0;
    bool bootBackRetry = false;
    if (fCopyLock && __atomic_load_n(&fBootBackRetryActive, __ATOMIC_ACQUIRE)) {
        IOLockLock(fCopyLock);
        if (fBootBackRetry.active) {
            bootBackRetry = true;
            fBootBackRetryDue = true;
            IOLockWakeup(fCopyLock, &fSlot, true);
            IOLockWakeup(fCopyLock, &fReadySlot, true);
        }
        IOLockUnlock(fCopyLock);
    }
    const bool hasSwapWork = fFrames != frames || queuedSwap || waitingSwap || fPipe.refreshLeft != 0 ||
                             unfinishedJob || bootBackRetry || timedHeld || relatchHeld;
    const bool zeroClientGate = __atomic_load_n(&fVblZeroClientMode, __ATOMIC_ACQUIRE) != 0;
    const bool vsyncClients = fVblClientGate.evaluate(zeroClientGate, rawVsyncClients, hasSwapWork);
    const bool hasActivity = hasSwapWork || vsyncClients;
    const int32_t idleStopOverride = __atomic_load_n(&fVblIdleStopOverride, __ATOMIC_ACQUIRE);
    const bool idleStop = goprefresh::resolveIdleStop(fFlipMode, fVblIdleStop, idleStopOverride);
    if (!fExternal && fVsyncEvent) {
        ensureDpuVsync();
        if (hasActivity)
            dpuVsyncActivity();
    }
    const bool hwLive = fHwVsyncLive && fVsyncEvent != nullptr;
    const goprefresh::VblDecision vbl = goprefresh::chooseVblSource(
        hwLive, fPowerPublish.isPublishedOff(),
        fExternal, fPlugged, idleStop, fVblDarkStop, fPipe.refreshLeft,
        unfinishedJob || bootBackRetry, waitingSwap, queuedSwap, hasActivity, vsyncClients, timedHeld);
    __atomic_store_n(&fVblSourceLast, static_cast<uint32_t>(vbl.source), __ATOMIC_RELEASE);
    __atomic_store_n(&fVblVsyncClientsLast, rawVsyncClients ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&fVblHwLiveLast, hwLive ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&fVblGraceLeftLast, fVblClientGate.graceLeft, __ATOMIC_RELAXED);
    const bool idleEdge = fVblIdleHysteresis.update(vbl.idleStopped, hasActivity);
    if (idleEdge) {
        fIdleStops++;
        if (fPacing)
            fPacing->periodTracker.breakRun();
        __atomic_fetch_add(&fVblIdleStopsTotal, 1ull, __ATOMIC_RELAXED);
        if (zeroClientGate && !fExternal && fVsyncEvent && !hasSwapWork)
            dpuVsyncDisable();
    }
    fVblIdle = fVblIdleHysteresis.idle;
    if (vbl.darkStopped && !fVblStopped) {
        __atomic_fetch_add(&fVblDarkStopsTotal, 1ull, __ATOMIC_RELAXED);
        if (++fVblStops <= 4 || fVblStops % 64 == 0)
            GOPLOG("display off: the VBL tick stopped, nothing queued or to refresh (stop %u; native-gop-display-vbl=0 keeps it)\n", fVblStops);
    }
    fVblStopped = vbl.darkStopped;
    const bool keepTimerForGrace = vbl.idleStopped && !fVblIdle && !hwLive && !fPowerPublish.isPublishedOff() && !fExternal;
    if (!vbl.armSoftTimer && !keepTimerForGrace) {
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    if (timedHeld) {
        const uint64_t effPeriod = effectivePeriodAbs();
        uint64_t minWaitAbs = 0, maxWaitAbs = 0;
        nanoseconds_to_absolutetime(500000ULL, &minWaitAbs);
        nanoseconds_to_absolutetime(16000000ULL, &maxWaitAbs);
        const uint64_t nowAbs = mach_absolute_time();
        const uint64_t lastVsyncAbs = fHwVsyncLive ? __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE) : 0;
        fVBLDue = goprefresh::timedHeldDeadlineAbs(nowAbs, lastVsyncAbs, effPeriod, minWaitAbs, maxWaitAbs);
        if (fRefreshContract)
            return fVBL->wakeAtTime(fVBLDue);
        uint64_t waitNs = 0;
        absolutetime_to_nanoseconds(fVBLDue > nowAbs ? (fVBLDue - nowAbs) : minWaitAbs, &waitNs);
        return fVBL->setTimeoutUS(static_cast<UInt32>(waitNs / 1000ULL));
    }
    uint64_t period;
    nanoseconds_to_absolutetime(1000000000ULL / fRefreshHz, &period);
    if (fRefreshContract) {   // GopRefresh.h nextDeadline: on a grid one period apart; a submission mid-period keeps the phase
        fVBLDue = goprefresh::nextDeadline(fVBLDue, mach_absolute_time(), period);
        return fVBL->wakeAtTime(fVBLDue);
    }
    fVBLDue = mach_absolute_time() + period;
    return fVBL->setTimeoutUS(1000000 / fRefreshHz);
}

bool NativeGopDisplay::vsyncClientsWanted() const
{
#if NATIVE_GOP_IOMFB_ABI == 2
    static_assert(kVsyncClients % alignof(void *) == 0 && kVsyncClients + sizeof(void *) <= kFamilyBytes,
                  "vsync list outside ABI 2");
    void *head = nullptr;
    memcpy(&head, reinterpret_cast<const uint8_t *>(this) + kVsyncClients, sizeof(head));
    return head != nullptr;
#else
    // ABI 1 has no verified client-list offset. Keep timer-driven delivery.
    return false;
#endif
}

uint64_t NativeGopDisplay::effectivePeriodAbs() const
{
    if (fPeriodEstEnabled) {
        const uint64_t calibrated = __atomic_load_n(&fCalibratedPeriodAbs, __ATOMIC_ACQUIRE);
        if (calibrated)
            return calibrated;
    }
    uint64_t nominal = 0;
    nanoseconds_to_absolutetime(1000000000ULL / (fRefreshHz ? fRefreshHz : 60u), &nominal);
    return nominal;
}

void NativeGopDisplay::dispatchVsyncNotify(uint64_t edgeAbs, uint64_t periodAbs)
{
    if (fExternal || !edgeAbs || !periodAbs)
        return;
    if (fPowerPublish.isPublishedOff())
        return;
    if (!vsyncClientsWanted())
        return;
    if (fLastVsyncNotifyAbs && (edgeAbs <= fLastVsyncNotifyAbs || edgeAbs - fLastVsyncNotifyAbs < (periodAbs * 3) / 4))
        return;
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t nowCont = get_current_absolute_time();
    const uint64_t sleepDelta = nowCont >= nowAbs ? nowCont - nowAbs : 0;
    const uint64_t edgeCont = edgeAbs + sleepDelta;
    if (!edgeCont)
        return;
    fLastVsyncNotifyAbs = edgeAbs;
#if NATIVE_GOP_IOMFB_ABI == 2
    iomfbSwapNotifyDispatch(this, edgeAbs, edgeCont, periodAbs);
#else
    (void)edgeCont;
#endif
}

bool NativeGopDisplay::swapNotDue(IOMFBSwapIORequest *swap)
{
#if NATIVE_GOP_IOMFB_ABI == 2
    if (fExternal || !swap || !fHwVsyncLive || !fTimedPresent)
        return false;
    uint64_t requestedCont = 0, acceptedCont = 0;
    memcpy(&requestedCont, reinterpret_cast<const uint8_t *>(swap) + kSwapInfoA, sizeof(requestedCont));
    if (!requestedCont)
        return false;
    memcpy(&acceptedCont, reinterpret_cast<const uint8_t *>(swap) + kSwapAcceptedTime, sizeof(acceptedCont));
    const uint64_t calibrated = fPeriodEstEnabled ? __atomic_load_n(&fCalibratedPeriodAbs, __ATOMIC_ACQUIRE) : 0ull;
    const uint64_t periodAbs = effectivePeriodAbs();
    if (!periodAbs)
        return false;
    uint64_t horizonAbs = 0;
    nanoseconds_to_absolutetime(1000000000ULL, &horizonAbs);
    const goprefresh::PresentQuery query{
        mach_absolute_time(),
        get_current_absolute_time(),
        __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE),
        periodAbs,
        horizonAbs,
        acceptedCont,
        calibrated != 0,
        fAntiLatchup,
        false,
    };
    const goprefresh::PresentVerdict verdict = goprefresh::evaluatePresent(requestedCont, query);
    if (verdict == goprefresh::PresentVerdict::EscapeLatchup && fPacing)
        ++fPacing->latchupBroken;
    if (goprefresh::presentReady(verdict))
        return false;
    if (fPacing)
        ++fPacing->timedDeferred;
    return true;
#else
    (void)swap;
    return false;
#endif
}

IOService *NativeGopDisplay::lookupDpuForVsync(bool allowThrottle)
{
    IOService *dpu = dpuService(!allowThrottle);
    return dpu ? dpu : __atomic_load_n(&fDpu, __ATOMIC_ACQUIRE);
}

void NativeGopDisplay::ensureDpuVsync()
{
    if (fExternal || !fDpuVsyncSymbol || !fVsyncEvent)
        return;
    IOService *dpu = lookupDpuForVsync(!fDpuVsyncRegistered);
    if (!dpu)
        return;
    PianoDpuVsyncRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuVsyncVersion;
    req.op = fDpuVsyncRegistered ? kPianoDpuVsyncQuery : kPianoDpuVsyncRegister;
    req.callback = fDpuVsyncRegistered ? nullptr : &NativeGopDisplay::vsyncIrqCallback;
    req.context = fDpuVsyncRegistered ? nullptr : this;
    if (dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
        if (!fDpuVsyncRegistered) {
            fDpuVsyncRegistered = true;
            GOPLOG("hardware vsync subscribed via PianoDpu (irqLive %u)\n", req.irqLive);
        }
        fHwVsyncLive = req.irqLive != 0;
        if (req.timestampAbs && !__atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fVsyncAbs, req.timestampAbs, __ATOMIC_RELEASE);
            __atomic_store_n(&fVsyncSeq, req.seq, __ATOMIC_RELEASE);
        }
    }
}

void NativeGopDisplay::dpuVsyncActivity()
{
    if (fExternal || !fDpuVsyncSymbol)
        return;
    IOService *dpu = lookupDpuForVsync(true);
    if (!dpu)
        return;
    PianoDpuVsyncRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuVsyncVersion;
    req.op = kPianoDpuVsyncActivity;
    const uint32_t hz = fRefreshHz ? fRefreshHz : 120u;
    req.idleFrames = (kPianoDpuVsyncOffDelayMs * hz) / 1000u;
    if (dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess)
        fHwVsyncLive = req.irqLive != 0;
}

void NativeGopDisplay::dpuVsyncDisable()
{
    if (fExternal || !fDpuVsyncSymbol)
        return;
    IOService *dpu = lookupDpuForVsync(false);
    if (!dpu)
        return;
    PianoDpuVsyncRequest req{};
    req.size = sizeof(req);
    req.version = kPianoDpuVsyncVersion;
    req.op = kPianoDpuVsyncDisable;
    dpu->callPlatformFunction(fDpuVsyncSymbol, false, &req, nullptr, nullptr, nullptr);
}

void NativeGopDisplay::vsyncIrqCallback(void *context, uint64_t tsAbs, uint64_t seq)
{
    auto *self = static_cast<NativeGopDisplay *>(context);
    const uint64_t prev = __atomic_load_n(&self->fVsyncAbs, __ATOMIC_RELAXED);
    uint32_t deltaUs = 0;
    if (prev && tsAbs > prev) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(tsAbs - prev, &ns);
        deltaUs = ns / 1000ull > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(ns / 1000ull);
    }
    __atomic_store_n(&self->fVsyncPrevAbs, prev, __ATOMIC_RELEASE);
    __atomic_store_n(&self->fVsyncAbs, tsAbs, __ATOMIC_RELEASE);
    __atomic_store_n(&self->fVsyncSeq, seq, __ATOMIC_RELEASE);
    ERHAI_TRACE(self->fTrace, kErhaiTraceVsync, static_cast<uint32_t>(seq), deltaUs, 3u);
    if (self->fVsyncEvent)
        self->fVsyncEvent->interruptOccurred(nullptr, nullptr, 0);
}

void NativeGopDisplay::vsyncAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    const uint64_t edgeAbs = __atomic_load_n(&display->fVsyncAbs, __ATOMIC_ACQUIRE);
    const uint64_t prevAbs = __atomic_load_n(&display->fVsyncPrevAbs, __ATOMIC_ACQUIRE);
    const uint64_t edgeSeq = __atomic_load_n(&display->fVsyncSeq, __ATOMIC_ACQUIRE);
    uint64_t nominalAbs = 0;
    nanoseconds_to_absolutetime(1000000000ULL / (display->fRefreshHz ? display->fRefreshHz : 60u), &nominalAbs);
    if (display->fPeriodEstEnabled && display->fPacing && edgeAbs &&
        (prevAbs ? display->fPacing->periodTracker.observe(edgeAbs, prevAbs, nominalAbs)
                 : display->fPacing->periodTracker.record(edgeAbs, nominalAbs)))
        __atomic_store_n(&display->fCalibratedPeriodAbs, display->fPacing->periodTracker.periodAbs, __ATOMIC_RELEASE);
    display->fPrevVblTs = edgeAbs;
    if (display->fPacing && edgeAbs) {
        // PR #30 (94af491449): update PLL anchor on genuine HW VBlank and clear latchCoarseWake
        // before any latch callback so HW-TE completions never misclassify as CoarseOvershoot.
        display->fPacing->latchTracker.onHwVblankTick(
            display->fPeriodEstEnabled, edgeAbs,
            display->fRelatchTimer != nullptr && display->fPacing->relatch.pending,
            [display]() {
                if (display->fRelatchTimer)
                    display->fRelatchTimer->cancelTimeout();
            },
            [display]() {
                display->fPacing->relatch.onTick();
            });
    } else {
        if (display->fPacing)
            display->fPacing->relatch.onTick();
        if (display->fRelatchTimer)
            display->fRelatchTimer->cancelTimeout();
    }
    display->emitNoteVbl_gated();
    display->dispatchVsyncNotify(edgeAbs, display->effectivePeriodAbs());
    display->recordVblankEdge(edgeAbs, edgeSeq);
    display->fTickRuns++;
    display->fHwVsyncTicks++;
    __atomic_fetch_add(&display->fVblHwFiresTotal, 1ull, __ATOMIC_RELAXED);
    display->fInVblTick = true;
    display->swap_begin_gated();
    display->fInVblTick = false;
}

bool NativeGopDisplay::anySwapQueueActive() const
{
    auto *self = const_cast<NativeGopDisplay *>(this);
    return __atomic_load_n(&fInFlightCount, __ATOMIC_ACQUIRE) != 0 ||
           __atomic_load_n(&at<IOMFBSwapIORequest *>(self, kCurrentSwap), __ATOMIC_ACQUIRE) != nullptr ||
           __atomic_load_n(&at<IOMFBSwapIORequest *>(self, kSwapQueueFirst), __ATOMIC_ACQUIRE) != nullptr ||
           __atomic_load_n(&at<IOMFBSwapIORequest *>(self, kFenceQueueFirst), __ATOMIC_ACQUIRE) != nullptr;
}

void NativeGopDisplay::wakeSwapWaiters()
{
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    IOLockLock(lock);
    if (fPacing && fSwapWaitActive != 0)
        thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
    IOLockUnlock(lock);
}

void NativeGopDisplay::stopSwapWaiters()
{
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    IOLockLock(lock);
    fSwapWaitStopping = true;
    if (fPacing && fSwapWaitActive != 0)
        thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
    while (fSwapWaitActive != 0)
        IOLockSleep(lock, &fSwapWaitActive, THREAD_UNINT);
    __atomic_store_n(&fSwapWaitLock, static_cast<IOLock *>(nullptr), __ATOMIC_RELEASE);
    IOLockUnlock(lock);
    IOLockFree(lock);
}

// On the work loop, where the family's queues and its current slot hold still: with nothing queued, current or in flight and no
// submit between its timeline note and the family's queue, whatever the timeline still has outstanding finished unseen.
void NativeGopDisplay::reconcileIdle_gated()
{
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock || (fInFlight && !fInFlight->empty()) || at<IOMFBSwapIORequest *>(this, kCurrentSwap) ||
        at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) || at<IOMFBSwapIORequest *>(this, kFenceQueueFirst))
        return;
    IOLockLock(lock);
    if (fPacing && fSubmittingSwaps == 0 && fPacing->swapTimeline.outstandingCount) {
        fPacing->swapTimeline.reconcileIdleQueue();
        if (fSwapWaitActive != 0)
            thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
    }
    IOLockUnlock(lock);
}

// The family completed or dropped swapID (notify_swap_done_gated, clean_queue_gated) or aborted it (abort_swap_gated).
void NativeGopDisplay::finishSwap(uint32_t swapID)
{
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    uint64_t latchAbs = __atomic_load_n(&fLastLatchAbs, __ATOMIC_ACQUIRE);
    if (!latchAbs)
        latchAbs = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
    uint64_t latchNs = 0;
    if (latchAbs)
        absolutetime_to_nanoseconds(latchAbs, &latchNs);
    IOLockLock(lock);
    if (fPacing) {
        const bool hadEntry = swapID != 0 && fPacing->swapTimeline.isOutstanding(swapID);
        fPacing->swapTimeline.noteFinished(swapID, latchNs);
        if (swapID)
            fPacing->swapSync.cancel(swapID);
        if (fSwapWaitActive != 0 && (hadEntry || swapID == 0 || fPacing->swapTimeline.evicted != 0))
            thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
    }
    IOLockUnlock(lock);
}

void NativeGopDisplay::recordVblankEdge(uint64_t edgeAbs, uint64_t hwSeq)
{
    IOLock *const lock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    uint64_t tsNs = 0;
    if (edgeAbs)
        absolutetime_to_nanoseconds(edgeAbs, &tsNs);
    IOLockLock(lock);
    if (fPacing) {
        fPacing->swapTimeline.noteVblank(hwSeq, tsNs);
        if (fSwapWaitActive != 0)
            thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
    }
    IOLockUnlock(lock);
}

IOReturn NativeGopDisplay::abort_swap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *head,
                                            IOMFBSwapCompletionState state)
{
    const uint32_t abortedID = swap ? at<uint32_t>(swap, kSwapID) : 0;
    const IOReturn ret = IOMobileFramebufferLegacy::abort_swap_gated(swap, head, state);
    finishSwap(abortedID);
    reconcileIdle_gated();
    return ret;
}

// The swap_wait contract is SwapChainTimeline.h's; the wait ends at a latch, a VBlank or a completion, or with kIOReturnTimeout at
// the caller's deadline.
IOReturn NativeGopDisplay::swap_wait(IOMobileFramebufferUserClient *client, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    const bool offline = (__atomic_load_n(&at<uint8_t>(this, kHardwareStarted), __ATOMIC_ACQUIRE) & 1u) != 0 &&
                         __atomic_load_n(&at<uint32_t>(this, kHardwarePowered), __ATOMIC_ACQUIRE) == 0;
    if (!waitLock || offline || gopswap::isPowerWaitOption(options)) {
        const IOReturn familyResult = IOMobileFramebufferLegacy::swap_wait(client, swapID, options, timeout);
        ERHAI_TRACE(fTrace, kErhaiTraceSwapWait, swapID, goprefresh::packSwapWaitB(familyResult, familyResult),
                    goprefresh::packSwapWaitC(__atomic_load_n(&at<uint32_t>(this, kLastCompletedSwap), __ATOMIC_ACQUIRE), options));
        return familyResult;
    }

    if ((options & gopswap::kSwapWaitNonBlocking) == 0 && !fExternal)
        dpuVsyncActivity();

    IOReturn result = kIOReturnSuccess;
    bool unexpectedFailure = false;
    bool delegateOffline = false;
    IOLockLock(waitLock);
    if (fSwapWaitStopping || !fPacing) {
        IOLockUnlock(waitLock);
        return kIOReturnOffline;
    }
    ++fSwapWaitActive;
    const uint64_t entryVblanks = fPacing->swapTimeline.vblankCount;
    uint64_t deadlineAbs = 0;   // timeout 0: no deadline, matching IOMobileFramebufferLegacy::swap_wait_gated
    if (timeout)
        clock_interval_to_deadline(timeout, kMillisecondScale, &deadlineAbs);
    for (;;) {
        if (fSwapWaitStopping) {
            result = kIOReturnOffline;
            break;
        }
        if ((__atomic_load_n(&at<uint8_t>(this, kHardwareStarted), __ATOMIC_ACQUIRE) & 1u) != 0 &&
            __atomic_load_n(&at<uint32_t>(this, kHardwarePowered), __ATOMIC_ACQUIRE) == 0) {
            delegateOffline = true;
            break;
        }
        const bool queueActive = anySwapQueueActive() || fSubmittingSwaps != 0;
        const bool deadlinePassed = deadlineAbs && mach_absolute_time() >= deadlineAbs;
        const gopswap::WaitDecision decision =
            fPacing->swapTimeline.evaluate(swapID, options, timeout, entryVblanks, queueActive, deadlinePassed);
        if (decision.verdict == gopswap::WaitVerdict::CompleteNow) {
            fWaitReleased++;
            result = kIOReturnSuccess;
            break;
        }
        if (decision.verdict == gopswap::WaitVerdict::NonBlockingBusy) {
            result = kIOReturnBusy;
            break;
        }
        if (decision.verdict == gopswap::WaitVerdict::TimedOut) {
            fWaitTimeouts++;
            result = kIOReturnTimeout;
            break;
        }
        // Armed under fSwapWaitLock, woken by a flip latch, a hardware VBlank or a completion. Without a deadline the state is looked
        // at again every 5 s, matching the family's own sleep slice (swap_wait_gated: clock_interval_to_deadline(5000, kMillisecondScale)).
        uint64_t sliceAbs = 0;
        clock_interval_to_deadline(5000, kMillisecondScale, &sliceAbs);
        const wait_result_t wr = assert_wait_deadline(reinterpret_cast<event_t>(&fPacing->swapTimeline), THREAD_ABORTSAFE,
                                                      deadlineAbs && deadlineAbs < sliceAbs ? deadlineAbs : sliceAbs);
        IOLockUnlock(waitLock);
        wait_result_t blockRes = wr;
        if (wr == THREAD_WAITING)
            blockRes = thread_block(THREAD_CONTINUE_NULL);
        IOLockLock(waitLock);
        if (fSwapWaitStopping) {
            result = kIOReturnOffline;
            break;
        }
        if (blockRes == THREAD_INTERRUPTED) {
            result = kIOReturnAborted;
            unexpectedFailure = true;
            break;
        }
    }
    --fSwapWaitActive;
    if (fSwapWaitStopping && fSwapWaitActive == 0)
        IOLockWakeup(waitLock, &fSwapWaitActive, true);
    IOLockUnlock(waitLock);

    if (delegateOffline)
        return IOMobileFramebufferLegacy::swap_wait(client, swapID, options, timeout);

    const uint32_t lastDone = __atomic_load_n(&at<uint32_t>(this, kLastCompletedSwap), __ATOMIC_ACQUIRE);
    ERHAI_TRACE(fTrace, kErhaiTraceSwapWait, swapID, goprefresh::packSwapWaitB(result, result),
                goprefresh::packSwapWaitC(lastDone, options));
    if (unexpectedFailure && (++fWaitFailures <= 20 || fWaitFailures % 1000 == 0))
        GOPLOG("swap_wait(%u, 0x%x, %u) = 0x%x (%llu failures): last %u power %u/%u powered %u started 0x%x current %p queue %p\n",
              swapID, options, timeout, result, fWaitFailures, lastDone, at<uint32_t>(this, kSystemPowerState),
              at<uint32_t>(this, kAPIPowerState), __atomic_load_n(&at<uint32_t>(this, kHardwarePowered), __ATOMIC_ACQUIRE),
              at<uint8_t>(this, kHardwareStarted),
              at<IOMFBSwapIORequest *>(this, kCurrentSwap), at<IOMFBSwapIORequest *>(this, kSwapQueueFirst));
    return result;
}

IOReturn NativeGopDisplay::swap_start(unsigned int *swapID, IOUserClient *client)
{
    const IOReturn result = IOMobileFramebufferLegacy::swap_start(swapID, client);
    ERHAI_TRACE(fTrace, kErhaiTraceSwapStart, swapID ? *swapID : 0u, static_cast<uint32_t>(result),
                at<uint32_t>(this, kLastCompletedSwap));
    return result;
}

// Diagnostic: when each swap arrives. The family holds a swap until its surfaces' fences have passed (swap_apply_fences_gated), so
// submit -> programmed is how long the swap waited for its renderer.
IOReturn NativeGopDisplay::swap_submit(IOMFBSwapRec *rec, IOUserClient *client, unsigned int *out)
{
    uint32_t recSwapID = 0;
    if (rec) {
        memcpy(&recSwapID, reinterpret_cast<const uint8_t *>(rec) + kRecSwapID, sizeof(recSwapID));
        fSubmitTime[recSwapID % 16] = mach_absolute_time();
        erhaiTrace(fTrace, kErhaiTraceSwapSubmit, recSwapID);
    }
    uint32_t prevSubmitted = 0;
    bool prevHadSubmitted = false;
    IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    uint64_t submitHoldWatermark = 0;
    uint32_t submitFence = 0;
    bool submitFenced = false;
    if (recSwapID && waitLock && ensureGpu() && !gpuFrameActive()) {
        submitHoldWatermark = gpuHoldWatermark();
        if (!submitHoldWatermark && gpuFence(&submitFence))
            submitFenced = true;
    }
    if (waitLock) {
        IOLockLock(waitLock);
        ++fSubmittingSwaps;
        if (fPacing) {
            prevSubmitted = fPacing->swapTimeline.submittedSwapID;
            prevHadSubmitted = fPacing->swapTimeline.hasSubmitted;
            if (recSwapID) {
                fPacing->swapTimeline.noteSubmit(recSwapID);
                if (submitHoldWatermark || submitFenced)
                    fPacing->swapSync.record(recSwapID, submitHoldWatermark, submitFenced, submitFence);
            }
        }
        IOLockUnlock(waitLock);
    }
    if (rec && fBacklightCallout)
        swapBrightness(reinterpret_cast<const uint8_t *>(rec));
    const IOReturn ret = IOMobileFramebufferLegacy::swap_submit(rec, client, out);
    if (waitLock) {
        IOLockLock(waitLock);
        --fSubmittingSwaps;
        if (fPacing) {
            if (ret != kIOReturnSuccess) {
                if (recSwapID) {
                    fPacing->swapTimeline.rollbackSubmit(recSwapID, prevSubmitted, prevHadSubmitted);
                    fPacing->swapSync.cancel(recSwapID);
                }
                if (fSwapWaitActive != 0)
                    thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
            } else if (out && *out && *out != recSwapID) {
                if (recSwapID) {
                    fPacing->swapTimeline.rollbackSubmit(recSwapID, prevSubmitted, prevHadSubmitted);
                    fPacing->swapSync.cancel(recSwapID);
                }
                fPacing->swapTimeline.noteSubmit(*out);
                if (submitHoldWatermark || submitFenced)
                    fPacing->swapSync.record(*out, submitHoldWatermark, submitFenced, submitFence);
            }
        }
        IOLockUnlock(waitLock);
    }
    return ret;
}

// Keep the policy veto separate from the system and WindowServer votes.
// Serializing all three on the display work loop also orders backlight gating.
IOReturn NativeGopDisplay::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (!name || !name->isEqualTo("piano-display-blank"))
        return IOMobileFramebufferLegacy::callPlatformFunction(name, wait, p1, p2, p3, p4);
    if (fExternal || !getWorkLoop()) return kIOReturnNotReady;
    return getWorkLoop()->runAction([](OSObject *owner, void *blank, void *, void *, void *) -> IOReturn {
        auto *display = static_cast<NativeGopDisplay *>(owner);
        if (!display->fPacing || display->fCopyStop) return kIOReturnNotReady;
        display->fPacing->policyBlank = blank != nullptr;
        return display->do_power_state_change_gated();
    }, this, p1);
}

// AppleParavirtDisplay::do_power_state_change_gated: the display is on while both the system and WindowServer (setAPIPowerState)
// want it on; each change goes to WindowServer as a power state notification. The copy worker orders the opt-in physical
// transition around the jobs it presents, outside this gate.
IOReturn NativeGopDisplay::do_power_state_change_gated()
{
    const uint32_t system = at<uint32_t>(this, kSystemPowerState);
    const uint32_t api = at<uint32_t>(this, kAPIPowerState);
    const bool on = system && api && !(fPacing && fPacing->policyBlank);
    auto publish = [&](bool target) {
        bool logSuppressed = false;
        if (fPowerPublish.allowPublish(target, system, api, &logSuppressed))
            publishDisplayPower(target);
        else if (logSuppressed)
            GOPLOG("suppressing early piano-display-power=false before first on (system=%u api=%u)\n", system, api);
    };
    if (fDpuPanel) {
        if (!on) {
            publish(false);
            if (fBacklightCallout)
                backlightCallout(false);
        }
        IOLockLock(fCopyLock);
        fPanelSystem = system;
        fPanelAPI = api;
        if (!on && fPacing)
            fPacing->wakeBacklightGate.cancel();
        if (fPanelPower.request(on, fPacing && fPacing->panelRetry.exhausted)) {
            if (fPacing) fPacing->panelRetry = {};
            IOLockWakeup(fCopyLock, &fSlot, true);
            signalFenceAbortForPower(!on);
            IOLockWakeup(fCopyLock, &fReadySlot, true);
        } else {
            signalFenceAbortForPower(!fPanelPower.wantedOn);
        }
        const bool publishOn = on && fPanelPower.canPresent();
        const bool deferBacklight = fPacing && fPacing->wakeBacklightGate.shouldDeferBacklight();
        IOLockUnlock(fCopyLock);
        if (on)
            fPowerPublish.noteOn();
        if (publishOn) {
            publish(true);
            if (fBacklightCallout && !deferBacklight)
                backlightCallout(true);
        }
    } else {
        if (!fExternal)
            publish(on);
        if (fBacklightCallout)
            backlightCallout(on);
    }
    if (on == fDisplayOn)
        return kIOReturnSuccess;
    fDisplayOn = on;
    __atomic_store_n(&at<uint32_t>(this, kHardwarePowered), uint32_t(on), __ATOMIC_RELEASE);
    GOPLOG("display %s\n", on ? "on" : "off");
    if (!on) {
        if (!fExternal)
            flushScanoutSwap(mach_absolute_time());
        wakeSwapWaiters();
    }
    if (!on && !fExternal) {
        dpuVsyncDisable();
        if (fEarlyDone) fEarlyDone->resetTiming();
        fEarlyScreenHeld = false;
        if (fPacing) {
            fPacing->relatch.cancel();
            fPacing->latchTracker.reset();
            fPacing->periodTracker.reset();
        }
        if (fRelatchTimer)
            fRelatchTimer->cancelTimeout();
        fVblClientGate.reset();
        fVblIdleHysteresis.reset();
        __atomic_store_n(&fVblGraceLeftLast, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&fVblSourceLast, static_cast<uint32_t>(goprefresh::VblSource::Stopped), __ATOMIC_RELEASE);
        __atomic_store_n(&fCalibratedPeriodAbs, 0ull, __ATOMIC_RELEASE);
        fLastVsyncNotifyAbs = 0;
    }
    // With piano-dpu-panel=1|2 the copy worker hands transitions to PianoDpu synchronously (setPanelPower); without it,
    // PianoDpu tracks display power and replays Night Shift automatically from piano-display-power via DisplayFollow.
    powerstate_notify(true, on);
    if (on && !fDpuPanel && (fVblStopped || fVblIdle))
        swap_begin_gated();
    return kIOReturnSuccess;
}

// The PianoDpu slice service, looked up at once (now) or at most once a second (the swap
// path), retained once found.
IOService *NativeGopDisplay::dpuService(bool now)
{
    IOService *found = __atomic_load_n(&fDpuSlices, __ATOMIC_ACQUIRE);
    if (found)
        return found;
    if (!now) {
        const uint64_t t = mach_absolute_time();
        if (t < __atomic_load_n(&fDpuSlicesLookupNext, __ATOMIC_RELAXED))
            return nullptr;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        __atomic_store_n(&fDpuSlicesLookupNext, t + second, __ATOMIC_RELAXED);
    }
    OSDictionary *match = IOService::serviceMatching("PianoDpu");
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!dpu)
        return nullptr;
    if (!__atomic_compare_exchange_n(&fDpuSlices, &found, dpu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {   // another caller was first
        dpu->release();
        return found;
    }
    GOPLOG("PianoDpu service found: %s\n", dpu->getName());
    return dpu;
}

// Every call: "piano-display-power" (Sm8750Policy, PianoBacklight, PianoKeyboard read it), and on a change of it a property-change
// message to the interested clients. Their handlers run here, inside the framebuffer's gated power change: they only record it.
void NativeGopDisplay::publishDisplayPower(bool on)
{
    setProperty("piano-display-power", on);
    if (!fPowerPublish.recordPublish(on))
        return;
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-display-power"));
}

// The double as signed 16.16 with integer operations only (kernel code; the same as PianoBacklight's nitsFixedFromDouble, whose
// host test covers it): 0 for a negative, zero, NaN or infinite value, saturated at INT32_MAX.
static inline int32_t swapNitsFixed(uint64_t bits)
{
    const uint32_t exponent = uint32_t(bits >> 52) & 0x7ffu;
    if ((bits >> 63) || exponent == 0 || exponent == 0x7ffu)
        return 0;
    const uint64_t mantissa = (bits & ((uint64_t(1) << 52) - 1)) | (uint64_t(1) << 52);
    const int shift = int(exponent) - 1075 + 16;
    if (shift >= 0)
        return shift > 10 ? INT32_MAX : (mantissa << shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa << shift);
    return shift <= -64 ? 0 : (mantissa >> -shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa >> -shift);
}

// 2026-11-21 / SnapAdreno lockless pattern: capture WindowServer's brightness from the verified macOS 27.3
// (26C5035r) IOMFBSwapRec offsets (+0x3b4 flag, +0x3be double) atomically on swap_submit with zero locks,
// zero callouts and zero IORegistry writes; drain on the work loop in swap_begin_gated().
void NativeGopDisplay::swapBrightness(const uint8_t *rec)
{
    if (!kRecBrightnessKnown || !(rec[kRecBrightnessSet] & 1))
        return;
    uint64_t bits = 0;
    memcpy(&bits, rec + kRecBrightnessNits, sizeof bits);
    const bool zero = (bits << 1) == 0;
    if (!zero && ((bits >> 63) || ((bits >> 52) & 0x7ffu) == 0x7ffu)) {
        __atomic_fetch_add(&fSwapNitsRejected, 1u, __ATOMIC_RELAXED);
        return;
    }
    const int32_t decoded = swapNitsFixed(bits);
    const int32_t fixed = !zero && !decoded ? 1 : decoded;
    fSwapBrightnessQueue.submit(fixed);
}

void NativeGopDisplay::drainSwapBrightness()
{
    auto &queue = fSwapBrightnessQueue;
    if (!queue.hasWork())
        return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t now = ns / 1000000u;
    const uint32_t abandoned = queue.abandoned;
    const int32_t fixed = queue.take(now, fSwapNitsLast);
    if (queue.abandoned != abandoned)
        setProperty("erhai-swap-brightness-abandoned", uint64_t(queue.abandoned), 32);
    if (fixed == gopbrightness::Queue::none)
        return;
    IOService *backlight = backlightService();
    const IOReturn r = backlight ? backlight->callPlatformFunction("ErhaiBacklightNits", false,
        reinterpret_cast<void *>(uintptr_t(uint32_t(fixed))), nullptr, nullptr, nullptr) : kIOReturnNotReady;
    const bool retrying = queue.retries != 0;
    queue.complete(now, r == kIOReturnSuccess, r == kIOReturnNotReady || r == kIOReturnBusy);
    if (r != kIOReturnSuccess) {
        setProperty("erhai-swap-brightness-deferred", uint64_t(queue.deferred), 32);
        setProperty("erhai-swap-brightness-abandoned", uint64_t(queue.abandoned), 32);
    }
    if (r == kIOReturnSuccess) {
        if (retrying)
            setProperty("erhai-swap-brightness-recovered", uint64_t(queue.recovered), 32);
        fSwapNitsLast = fixed;
        setProperty("erhai-swap-brightness-nits-16.16", uint64_t(uint32_t(fixed)), 32);
        setProperty("erhai-swap-brightness-count", uint64_t(++fSwapNitsSent), 32);
    }
    if (r == kIOReturnSuccess && (fSwapNitsSent <= 8 || fSwapNitsSent % 64 == 0))
        GOPLOG("PianoSwapBrightnessV1 swap brightness 16.16 %d to PianoBacklight: %#x (%u sent)\n", fixed, r, fSwapNitsSent);
}

// piano-backlight=2: every call, with both power states as they are (PianoBacklight logs their raw values, so an intermediate state
// WindowServer might use for dimming shows up), only records a request there: nothing waits for the backlight's I2C.
IOService *NativeGopDisplay::backlightService()
{
    if (auto *service = __atomic_load_n(&fBacklight, __ATOMIC_ACQUIRE)) return service;
    OSDictionary *match = IOService::serviceMatching("ErhaiBacklight");
    IOService *service = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (service && !__sync_bool_compare_and_swap(&fBacklight, nullptr, service)) service->release();
    return __atomic_load_n(&fBacklight, __ATOMIC_ACQUIRE);
}

void NativeGopDisplay::backlightCallout(bool on)
{
    IOService *backlight = backlightService();
    if (!backlight) {
        GOPLOG("display %s: no PianoBacklight service yet (it reads piano-display-power when it starts)\n", on ? "on" : "off");
        return;
    }
    const uintptr_t system = at<uint32_t>(this, kSystemPowerState), api = at<uint32_t>(this, kAPIPowerState);
    backlight->callPlatformFunction("ErhaiBacklightDisplay", false, reinterpret_cast<void *>(uintptr_t(on)),
                                     reinterpret_cast<void *>(system), reinterpret_cast<void *>(api), nullptr);
}

// The copy worker drains the in-flight job before it gets here. On wake the
// work loop publishes display power and allows the backlight to light again.
// Returns true only when the panel is confirmed awake (for on==true) or after sleep handling.
bool NativeGopDisplay::setPanelPower(bool on, uintptr_t system, uintptr_t api)
{
    void *const enable = reinterpret_cast<void *>(uintptr_t(on));
    if (on) {
        if (fPanelNeedsWake) {
            IOService *dpu = dpuService(true);
            const IOReturn result = dpu ? dpu->callPlatformFunction("PianoDpuPanel", false, enable, nullptr, nullptr, nullptr)
                                        : kIOReturnNotReady;
            if (result == kIOReturnSuccess) {
                fPanelNeedsWake = false;
            } else {
                // Keep fPanelNeedsWake=true and do NOT allow backlightCallout(true) on
                // lockBusyOnly (kIOReturnBusy) or failed cold wake (kIOReturnIOError / gAsleep=true).
                fPanelNeedsWake = true;
                if (result == kIOReturnBusy)
                    GOPLOG("panel wake deferred (busy %#x), keeping backlight off for retry\n", result);
                else
                    GOPLOG("panel wake failed (%#x), keeping backlight off and wake pending for retry\n", result);
                return false;
            }
        } else if (fDpuNightShift) {
            // Backlight-only wake still needs the PCC replay.
            nightShiftCall("PianoDpuNightShiftModeSet");
        }
        if (fPanelTouch)
            fPanelTouch->callPlatformFunction(pianotouch::kFunctionPanel, false, enable, nullptr, nullptr, nullptr);
        OSSafeReleaseNULL(fPanelTouch);
        return true;
    }

    if (fPanelBacklightOnly)
        return true;   // the display gate has already queued the backlight blank
    IOService *dpu = dpuService(true);
    IOService *backlight = pianobacklight::service();
    if (!dpu || !backlight || !fBacklightCallout || backlight->callPlatformFunction(
            pianobacklight::kFunctionDisplay, false, nullptr, reinterpret_cast<void *>(system), reinterpret_cast<void *>(api),
            this) != kIOReturnSuccess) {
        GOPLOG("panel sleep refused: DPU service or confirmed backlight blank unavailable\n");
        return true;
    }
    if (fPanelWantsTouch) {
        if (!fPanelTouch) fPanelTouch = pianotouch::copyService();
        if (!fPanelTouch || fPanelTouch->callPlatformFunction(pianotouch::kFunctionPanel, false, nullptr, nullptr, nullptr,
                                                            nullptr) != kIOReturnSuccess) {
            GOPLOG("panel sleep refused: touch SPI did not park\n");
            return true;
        }
    }
    const IOReturn result = dpu->callPlatformFunction("PianoDpuPanel", false, nullptr, nullptr, nullptr, nullptr);
    if (result == kIOReturnTimeout)
        fPanelBacklightOnly = true;
    // A refusal after DCS started still needs the wake call to check whether the panel recovered.
    fPanelNeedsWake |= result == kIOReturnSuccess || result == kIOReturnIOError;
    if (result != kIOReturnSuccess && result != kIOReturnNotReady)
        GOPLOG("panel sleep refused by PianoDpu (%#x)\n", result);
    return true;
}

// AppleParavirtDisplay::program_hardware_gated (its slot 473): show the swap, then complete it. Every layer the swap hands over goes into
// the composition (GopCompose.h, since 2026-11-12): layer 0 the frame at (0, 0), layer 1 WindowServer's cursor at its origin (it swaps
// the cursor as a layer of its own, also alone: 'swap layers 0x2: 1: 128x128'), layers 2 and 3 only logged (no position is known for
// them; none was seen with a surface). The swap completes at once, unless the copy thread is reading a surface it takes off the screen
// (native-gop-display-defer=1) or, in flip mode, until its own job is done: then jobDoneAction completes it.
void NativeGopDisplay::program_hardware_gated()
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    uint64_t &submitted = fSubmitTime[swapID % 16];
    if (submitted) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - submitted, &waited);
        submitted = 0;
        fFenceWaits++;
        fFenceWaitNs += waited;
        if (waited > fFenceWaitMaxNs)
            fFenceWaitMaxNs = waited;
    }
    gopcompose::SwapLayers layers;
    layers.mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1);
    auto readLayerGeom = [swap](unsigned layer) {
        gopcompose::BaseGeometry g;   // unaligned words
        static_assert(sizeof(g.source) == 16);
        memcpy(&g.source, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect + 16u * layer, sizeof(g.source));
        memcpy(&g.destination, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect + 16u * layer, sizeof(g.destination));
        return g;
    };
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        layers.surface[layer] = (layers.mask >> layer & 1) ? at<IOSurface *>(swap, kSwapMainSurface + 8 * layer) : nullptr;
        if (layers.mask >> layer & 1) {
            const gopcompose::BaseGeometry g = readLayerGeom(layer);
            layers.source[layer] = g.source;
            layers.destination[layer] = g.destination;
            layers.geometryMask |= static_cast<uint8_t>(1u << layer);
        }
    }
    if (layers.mask & 2)
        layers.cursor = readLayerGeom(1);
    if ((layers.mask & 1) && layers.surface[0])
        layers.geometry = readLayerGeom(0);
    fSequence.next(swapID);
    if ((layers.mask & 1) && layers.surface[0]) {   // a new frame: what of it changed, if the swap says (unaligned words)
        uint32_t dirty[4];
        memcpy(dirty, reinterpret_cast<const uint8_t *>(swap) + kSwapDirtyRegion, sizeof(dirty));
        const bool valid = at<uint8_t>(swap, kSwapDirtyValid) & 1;
        layers.dirty = gopcompose::dirtyRegion(valid, dirty, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
        fPeriodFrames++;
        if (layers.dirty.known) {
            fDirtyFrames++;
            fDirtyFramesAll++;
        }
        // Another size, format or row length than the frame before (a display mode change): its region is about another picture.
        IOSurface *frame = static_cast<IOSurface *>(const_cast<void *>(layers.surface[0]));
        const uint64_t shape = (ioSurfaceWidth(frame) & 0xffff) << 48 | (ioSurfaceHeight(frame) & 0xffff) << 32 |
                               uint64_t(ioSurfacePixelFormat(frame) ^ uint32_t(ioSurfaceBytesPerRow(frame)));
        if (shape != fLastShape && fFrames && layers.dirty.known) {
            layers.dirty.known = false;
            if (++fShapeChanges <= 4)
                GOPLOG("damage: swap %u's frame is a %llux%llu surface of another shape than the last one: composed whole\n", swapID,
                       ioSurfaceWidth(frame), ioSurfaceHeight(frame));
        }
        fLastShape = shape;
        // A swap that never reached this driver since the last frame (dropped, aborted, cancelled) took its change along: whole.
        if (fSequence.takeGap() && layers.dirty.known && fFrames) {
            layers.dirty.known = false;
            if (++fSwapGaps <= 4 || fSwapGaps % 100 == 0)
                GOPLOG("damage: swap %u does not follow the last one programmed (%llu such gaps): its frame is composed whole\n", swapID,
                       fSwapGaps);
        }
        // The first regions, with the layer's own rectangles beside them (what WindowServer means by them is read from these lines).
        if (fDamageMode && (valid || fDirtyLogs < 2) && fDirtyLogs < 12) {
            fDirtyLogs++;
            uint32_t source[4], dest[4];
            memcpy(source, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect, sizeof(source));
            memcpy(dest, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect, sizeof(dest));
            GOPLOG("dirty region of swap %u: valid %u words %u %u %u %u -> %s %d,%d %dx%d; layer 0 source %u,%u %ux%u dest %u,%u %ux%u\n",
                   swapID, valid ? 1u : 0u, dirty[0], dirty[1], dirty[2], dirty[3],
                   layers.dirty.known ? (layers.dirty.rect.empty() ? "nothing changed:" : "rect") : "none (the frame is composed whole):",
                   layers.dirty.rect.x, layers.dirty.rect.y, layers.dirty.rect.w, layers.dirty.rect.h, source[0], source[1], source[2],
                   source[3], dest[0], dest[1], dest[2], dest[3]);
        }
        if (fDamageMode && fFrames == 99 && !fDirtyFramesAll)
            GOPLOG("damage: none of WindowServer's first 100 frames named a dirty region: every frame is composed whole\n");
    }
    noteLayers(layers, swapID);
    if (fMaxLayers >= 2) {
        gopcompose::SlotKind kinds[kSwapLayerCount] = {};
        for (unsigned i = 0; i < kSwapLayerCount; ++i) {
            if (!(layers.mask >> i & 1) || !layers.surface[i])
                continue;
            const IOSurface *s = static_cast<const IOSurface *>(layers.surface[i]);
            const uint64_t sw = ioSurfaceWidth(s), sh = ioSurfaceHeight(s);
            if (fMaxLayers >= 3) {
                const bool small = sw > 0 && sh > 0 && sw <= 512 && sh <= 512;
                const IOSurfaceOriginAndExtents ext = small ? ioSurfaceOriginAndExtents(const_cast<IOSurface *>(s))
                                                            : IOSurfaceOriginAndExtents{};
                const bool curExt = small && gopcompose::hasValidCursorExtents(uint32_t(sw), uint32_t(sh), ext.words);
                kinds[i] = gopcompose::slotKindMultiLayer(i, ioSurfacePixelFormat(s), sw, sh,
                                                          fVideo.v_width, fVideo.v_height, curExt);
            } else {
                kinds[i] = gopcompose::slotKind(i, ioSurfacePixelFormat(s), sw, sh,
                                                fVideo.v_width, fVideo.v_height);
            }
        }
        layers = (fMaxLayers >= 3) ? fLayerRoles.resolveMultiLayer(layers, kinds, &fPipe.layers)
                                   : fLayerRoles.resolve(layers, kinds, &fPipe.layers);
    }
    if (!fCursorMode) {   // native-gop-display-cursor=0: layer 1 is neither drawn nor held
        layers.mask &= ~2u;
        layers.surface[1] = nullptr;
    }
    gopcompose::SwapSync sync{};
    bool syncTaken = false;
    IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE);
    if (waitLock && swapID && fPacing) {
        IOLockLock(waitLock);
        syncTaken = fPacing->swapSync.take(swapID, &sync);
        IOLockUnlock(waitLock);
    }
    const bool useGpuFrame = gpuFrameActive();
    bool hasHold = false;
    uint64_t holdWatermark = 0;
    bool fenced = false;
    uint32_t fence = 0, retired = 0;
    if (!useGpuFrame) {
        if (syncTaken) {
            hasHold = sync.holdWatermark != 0;
            holdWatermark = sync.holdWatermark;
            fenced = !hasHold && sync.fenced;
            fence = sync.fence;
        } else {
            holdWatermark = gpuHoldWatermark();
            hasHold = holdWatermark != 0;
            fenced = !hasHold && gpuFence(&fence, &retired);
        }
        if (fSurfaceSync && !hasHold) {
            IOSurface *s0 = static_cast<IOSurface *>(const_cast<void *>(layers.surface[0]));
            IOSurface *s1 = static_cast<IOSurface *>(const_cast<void *>(layers.surface[1]));
            IOSurface *s2 = (layers.contentOverlayValid && fMultiLayerMode)
                                ? static_cast<IOSurface *>(const_cast<void *>(layers.surface[2]))
                                : nullptr;
            uint32_t surfIssued = 0, surfRetired = 0, surfStatus = 0;
            if ((s0 || s1 || s2) && querySurfaceFences(s0, s1, s2, &surfIssued, &surfRetired, &surfStatus)) {
                if (static_cast<int32_t>(surfRetired - surfIssued) >= 0) {
                    fenced = false;
                    fence = 0;
                    retired = surfRetired;
                    if (fPacing)
                        __atomic_fetch_add(&fPacing->surfaceSyncElided, 1ull, __ATOMIC_RELAXED);
                } else {
                    fenced = true;
                    fence = surfIssued;
                    retired = surfRetired;
                    if (fPacing)
                        __atomic_fetch_add(&fPacing->surfaceSyncTargeted, 1ull, __ATOMIC_RELAXED);
                }
            } else if ((s0 || s1 || s2) && fPacing) {
                __atomic_fetch_add(&fPacing->surfaceSyncFallback, 1ull, __ATOMIC_RELAXED);
            }
        }
    }
    gopcompose::LayerChange change;
    Job job = fPipe.swapJob(layers, fenced, fence, fFlipMode, &change);
    if (job.kind == Job::kCursor) fPointerInput.notify(pianoperf::kPointer);
    if (hasHold)
        job.holdWatermark = holdWatermark;
    erhaiTrace(fTrace, kErhaiTraceSwapProgram, swapID, fenced ? fence : 0, uint32_t(job.content));
    ERHAI_TRACE(fTrace, kMuyuTraceSwapKind, swapID, uint32_t(job.content), uint32_t(job.kind));
    if (job.kind != Job::kNone) {
        if (fenced) {
            const bool fencePending = syncTaken ? !gpuRetired(fence) : (static_cast<int32_t>(retired - fence) < 0);
            if (fencePending)
                armGpuFenceDeadline(fence, true);
        } else if (hasHold) {
            armGpuFenceDeadline(0, true);
        }
    }
    for (const void *taken : change.taken)   // the layers' own references
        if (taken)
            reinterpret_cast<const OSObject *>(taken)->retain();
    if (change.base) {
        if (!fFrames++) {   // WindowServer's first frame: the verbose boot console stops drawing over the framebuffer
            if (!fExternal)
                PE_initialize_console(nullptr, kPEDisableScreen);
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            fFirstFrameMs = ns / 1000000ull;
            GOPLOG("first frame (swap %u)%s (at %llu ms)\n", swapID,
                   fExternal ? ": WindowServer draws on the second display" : "; boot console released from the screen", fFirstFrameMs);
        }
        uint64_t now = mach_absolute_time(), second = 0;
        if (gopcompose::shouldPublishFrameProperty(fFrames, now, fFramesSelectedPublishedAbs, fFramePropIntervalAbs)) {
            fFramesSelectedPublished = fFrames;
            fFramesSelectedPublishedAbs = now;
            setProperty("frames-selected", fFrames, 64); // Selection only; presentation is counted by runJob.
        }
        fLastFrameTime = now;
        absolutetime_to_nanoseconds(now - fSecondStart, &second);
        if (second >= 1000000000) {
            if (fSecondFrames > fPeakFps)
                fPeakFps = fSecondFrames;
            fSecondStart = now;
            fSecondFrames = 0;
        }
        fSecondFrames++;
        if (fDpuSwaps && fDpuSwapSymbol) {   // PianoDpu's refresh policy: a frame is shown
            IOService *dpu = dpuService(false);
            if (dpu)
                dpu->callPlatformFunction(fDpuSwapSymbol, false, nullptr, nullptr, nullptr, nullptr);
        }
    }
    // The job and the completion rule in one step under the lock: the copy thread cannot take a job that reads a surface this swap
    // releases between the check and the offer (the offer merges such a job into this one, which reads only what stays on screen).
    uint64_t earlyProgNs = 0;
    const bool tryEarlyDone = fEarlyDone && !fFlipMode && (layers.mask & 1u) && fDefer == gopcompose::kDeferAlways;
    bool earlyDoneActive = false;
    if (tryEarlyDone) {
        absolutetime_to_nanoseconds(mach_absolute_time(), &earlyProgNs);
        earlyDoneActive = fEarlyDone->active(earlyProgNs);
    }
    const uint32_t effectiveDefer = earlyDoneActive ? uint32_t(gopcompose::kDeferWhenRead) : fDefer;
    retainJob(job);
    IOLockLock(fCopyLock);
    const gopcompose::Admission admission =
        gopcompose::admitSwap2(fSlot, fFenceBusy, fReadySlot, fBusy, job, change, effectiveDefer);
    const uint64_t lastSerial = fInFlight ? fInFlight->lastSerial() : 0;
    const uint64_t waitSerial = admission.waitSerial > lastSerial ? admission.waitSerial : lastSerial;
    const bool wait = fInFlight ? fInFlight->mustWait(waitSerial, fDoneSerial) : (waitSerial && fDoneSerial < waitSerial);
    if (wait && fInFlight && fInFlight->empty())
        fWaitSerial = waitSerial;
    if (wait && admission.abortBusy)   // the refresh in the way stops at its next row
        __atomic_store_n(&fAbortSerial, fBusy.serial, __ATOMIC_RELEASE);
    if (admission.hadJob) {
        if (admission.offer == gopcompose::Offer::Taken)
            fCopyRequestTime = mach_absolute_time();
        IOLockWakeup(fCopyLock, &fSlot, true);
    }
    IOLockUnlock(fCopyLock);
    if (admission.hadJob && admission.offer == gopcompose::Offer::Merged) {
        if (!admission.displaced.refresh)
            fCopiesSkipped++;   // a swap's job the copy thread had no time for: this newer state replaces it
        releaseJob(admission.displaced);
    }
    for (const void *released : change.released)   // still held by any job that reads them
        if (released)
            reinterpret_cast<const OSObject *>(released)->release();
    if (wait && fInFlight) {
        if (fInFlight->push({swap, swapID, waitSerial, mach_absolute_time(),
                             job.kind == Job::kCursor && !job.ordered})) {
            __atomic_store_n(&fInFlightCount, fInFlight->count, __ATOMIC_RELEASE);
            fPipe.pending = true;
            fPipe.waitSerial = waitSerial;
            at<IOMFBSwapIORequest *>(this, kCurrentSwap) = nullptr;
            return;
        }
        GOPLOG("fInFlight full (%u) at swap %u: completing synchronously\n", fInFlight->count, swapID);
    }
    if (earlyDoneActive) {
        fEarlyScreenHeld = true;
        fEarlyDone->completed();
    }
    swap_complete_gated();
}

void NativeGopDisplay::setFlippedSurface(IOSurface *surface, const gopcompose::BaseGeometry &geometry, bool ubwc)
{
    if (surface)
        reinterpret_cast<OSObject *>(surface)->retain();
    if (fFlippedSurface)
        reinterpret_cast<OSObject *>(fFlippedSurface)->release();
    fFlippedSurface = surface;
    fFlippedGeometry = surface ? geometry : gopcompose::BaseGeometry{};
    fFlippedUbwc = surface && ubwc;
    if (!surface)
        setFlippedOverlay(nullptr, {});
}

void NativeGopDisplay::setFlippedOverlay(IOSurface *surface, const gopcompose::BaseGeometry &geometry)
{
    if (surface)
        reinterpret_cast<OSObject *>(surface)->retain();
    if (fFlippedOverlay)
        reinterpret_cast<OSObject *>(fFlippedOverlay)->release();
    fFlippedOverlay = surface;
    fFlippedOverlayGeometry = surface ? geometry : gopcompose::BaseGeometry{};
}

bool NativeGopDisplay::lookupOrWireSurfaceKey(IOSurface *surface, IOMemoryDescriptor *memory, MuyuGpuSurfaceKey *out)
{
    if (!surface || !memory || !out || !fPacing)
        return false;
    *out = {};
    const uint64_t memLen = static_cast<uint64_t>(memory->getLength());
    if (!memLen)
        return false;
    if (fAnchorLock)
        IOLockLock(fAnchorLock);
    for (unsigned i = 0; i < kAnchorCacheSlots; ++i) {
        AnchorPaSlot &slot = fPacing->anchorCache[i];
        if (slot.surface == surface && slot.memory == memory && slot.length == memLen && slot.anchorPa) {
            slot.seq = ++fPacing->anchorCacheSeq;
            out->firstPa = slot.anchorPa;
            out->middlePa = slot.middlePa;
            out->lastPa = slot.lastPa;
            out->pages = slot.pages;
            out->mapping = slot.seq;
            if (fAnchorLock)
                IOLockUnlock(fAnchorLock);
            return true;
        }
    }
    if (fAnchorLock)
        IOLockUnlock(fAnchorLock);

    uint64_t firstPa = 0, middlePa = 0, lastPa = 0;
    const PianoPrepared prep = pianoPrepareSurface(
        [memory](bool readOnly) {
            return memory->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess;
        });
    if (prep != pianoPrepareNone) {
        IOByteCount segLen = 0;
        firstPa = memory->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        const uint64_t midOff = (memLen / 2u) & ~4095ull;
        const uint64_t lastOff = memLen >= 4096u ? ((memLen - 4096u) & ~4095ull) : 0ull;
        middlePa = midOff ? memory->getPhysicalSegment(midOff, &segLen, kIOMemoryMapperNone) : firstPa;
        lastPa = lastOff ? memory->getPhysicalSegment(lastOff, &segLen, kIOMemoryMapperNone) : firstPa;
        memory->complete();
    }
    if (!firstPa || !middlePa || !lastPa)
        return false;
    const uint32_t pages = static_cast<uint32_t>((memLen + 4095ull) >> 12);
    IOSurface *oldSurface = nullptr;
    IOMemoryDescriptor *oldMemory = nullptr;
    uint64_t seqOut = 0;
    if (fAnchorLock)
        IOLockLock(fAnchorLock);
    unsigned existing = kAnchorCacheSlots;
    unsigned empty = kAnchorCacheSlots;
    unsigned oldest = 0;
    uint64_t oldestSeq = UINT64_MAX;
    for (unsigned i = 0; i < kAnchorCacheSlots; ++i) {
        AnchorPaSlot &slot = fPacing->anchorCache[i];
        if (slot.surface == surface && slot.memory == memory && slot.length == memLen && slot.anchorPa) {
            existing = i;
            break;
        }
        if (!slot.surface && empty == kAnchorCacheSlots)
            empty = i;
        else if (slot.surface && slot.seq < oldestSeq) {
            oldestSeq = slot.seq;
            oldest = i;
        }
    }
    if (existing < kAnchorCacheSlots) {
        AnchorPaSlot &slot = fPacing->anchorCache[existing];
        slot.seq = ++fPacing->anchorCacheSeq;
        seqOut = slot.seq;
    } else {
        const unsigned target = (empty < kAnchorCacheSlots) ? empty : oldest;
        AnchorPaSlot &dst = fPacing->anchorCache[target];
        oldSurface = dst.surface;
        oldMemory = dst.memory;
        reinterpret_cast<OSObject *>(surface)->retain();
        memory->retain();
        dst.surface = surface;
        dst.memory = memory;
        dst.length = memLen;
        dst.anchorPa = firstPa;
        dst.middlePa = middlePa;
        dst.lastPa = lastPa;
        dst.pages = pages;
        dst.seq = ++fPacing->anchorCacheSeq;
        seqOut = dst.seq;
    }
    if (fAnchorLock)
        IOLockUnlock(fAnchorLock);
    if (oldSurface)
        reinterpret_cast<OSObject *>(oldSurface)->release();
    if (oldMemory)
        oldMemory->release();
    out->firstPa = firstPa;
    out->middlePa = middlePa;
    out->lastPa = lastPa;
    out->pages = pages;
    out->mapping = seqOut;
    return true;
}

uint64_t NativeGopDisplay::lookupOrWireAnchorPa(IOSurface *surface, IOMemoryDescriptor *memory)
{
    MuyuGpuSurfaceKey key{};
    return lookupOrWireSurfaceKey(surface, memory, &key) ? key.firstPa : 0ull;
}

void NativeGopDisplay::clearAnchorCache()
{
    if (!fPacing)
        return;
    IOSurface *dropSurfaces[kAnchorCacheSlots]{};
    IOMemoryDescriptor *dropMemories[kAnchorCacheSlots]{};
    if (fAnchorLock)
        IOLockLock(fAnchorLock);
    for (unsigned i = 0; i < kAnchorCacheSlots; ++i) {
        dropSurfaces[i] = fPacing->anchorCache[i].surface;
        dropMemories[i] = fPacing->anchorCache[i].memory;
        fPacing->anchorCache[i] = AnchorPaSlot{};
    }
    if (fAnchorLock)
        IOLockUnlock(fAnchorLock);
    for (unsigned i = 0; i < kAnchorCacheSlots; ++i) {
        if (dropSurfaces[i])
            reinterpret_cast<OSObject *>(dropSurfaces[i])->release();
        if (dropMemories[i])
            dropMemories[i]->release();
    }
}

bool NativeGopDisplay::hasGpuUbwcCompanion(IOSurface *surface)
{
    if (!surface)
        return false;
    // TurnipMetal (GpuFrame active) uses deterministic SurfacePixels.h plane-0 layout with zero PA-registry queries.
    if (gpuFrameActive())
        return isSurfacePixelsCompressed(surface);
    if (__atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE) > 0 || fFlipUbwc)
        __atomic_store_n(&gUbwcScanoutEverEnabled, 1u, __ATOMIC_RELEASE);
    const bool ubwcEver = __atomic_load_n(&gUbwcScanoutEverEnabled, __ATOMIC_ACQUIRE) != 0u;
    const uint32_t format = ioSurfacePixelFormat(surface);
    if (format != gopcompose::kFormatBGRALossless && format != gopcompose::kFormatBGRA)
        return false;
    auto logFailClosed = [&](const char *why, IOReturn rc) {
        const uint32_t count = ++gUbwcQueryFailClosed;
        if (count <= 8u || (count % 100u) == 0u)
            GOPLOG("UBWC companion query fail-closed (%s rc=%#x fmt=%#x count=%u); refusing CPU linear read\n",
                   why, unsigned(rc), format, count);
    };
    auto failClosed = [&](const char *why, IOReturn rc) -> bool {
        if (!gopcompose::ubwcCompanionFailClosed(gopcompose::UbwcQueryOutcome::QueryFailed, ubwcEver))
            return false;
        logFailClosed(why, rc);
        return true;
    };
    if (!gopcompose::shouldQueryGpuUbwcCompanion(true, fGpuUbwcSymbol != nullptr,
                                                __atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE)))
        return failClosed("no-symbol", kIOReturnUnsupported);
    IOMemoryDescriptor *surfaceMem = ioSurfaceMemory(surface);
    if (!surfaceMem)
        return failClosed("no-mem", kIOReturnNoMemory);
    IOService *gpu = ensureGpu(true);
    if (!gpu)
        return failClosed("no-gpu", kIOReturnNotReady);
    const uint64_t anchorPa = lookupOrWireAnchorPa(surface, surfaceMem);
    if (!anchorPa)
        return failClosed("no-anchor", kIOReturnNoResources);
    MuyuGpuUbwcQuery q{};
    q.anchorPa = anchorPa;
    const IOReturn callRc = gpu->callPlatformFunction(fGpuUbwcSymbol, false, &q, nullptr, nullptr, nullptr);
    if (q.companion)
        static_cast<OSObject *>(q.companion)->release();
    static_assert(static_cast<int32_t>(kIOReturnSuccess) == gopcompose::kIOReturnSuccessCode, "kIOReturnSuccess drift");
    static_assert(static_cast<int32_t>(kIOReturnNotFound) == gopcompose::kIOReturnNotFoundCode, "kIOReturnNotFound drift");
    const char *why = nullptr;
    const bool block = gopcompose::ubwcQueryShouldBlockCpu(int32_t(callRc), q.found, ubwcEver, &why);
    if (block && why)
        logFailClosed(why, callRc);
    return block;
}

// PianoDpu's "PianoDpuFlip" (the copy thread only): surface on the panel, or with nullptr the boot framebuffer back. True once the
// hardware latched it. PianoDpu's service is looked up once a second until found (it registers only with piano-dpu=2).
bool NativeGopDisplay::dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool producerComplete,
                               const gopcompose::BaseGeometry *geometry, const CursorFlipInfo *cursor,
                               bool cursorOnlyReuse, const OverlayFlipInfo *contentOverlay)
{
    if (!fDpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fDpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
        IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!dpu)
            return false;
        fDpu = dpu;
        GOPLOG("flips through %s: a 'BGRA' swap is shown by the DPU itself, the others are copied\n", dpu->getName());
    }
    *request = {};
    request->size = sizeof(*request);
    request->version = kPianoDpuFlipVersion;
    if (cursorOnlyReuse)
        request->flags |= kPianoDpuFlipFlagCursorOnlyReuse;
    bool normalized = false;
    bool ubwc = false;
    IOMemoryDescriptor *ubwcCompanion = nullptr;
    if (surface) {
        const uint32_t format = ioSurfacePixelFormat(surface), planes = ioSurfacePlaneCount(surface);
        IOMemoryDescriptor *surfaceMem = ioSurfaceMemory(surface);
        if (!fSurfaceGeomLogged) {
            fSurfaceGeomLogged = true;
            const uint64_t memLen = surfaceMem ? static_cast<uint64_t>(surfaceMem->getLength()) : 0ull;
            GOPLOG("flip geom: %llux%llu fmt %#x planes %u row %llu off %llu alloc %llu B\n",
                   ioSurfaceWidth(surface), ioSurfaceHeight(surface), format, planes,
                   ioSurfaceBytesPerRow(surface), ioSurfaceBaseOffset(surface), memLen);
            for (uint32_t pi = 0; pi < planes && pi < 2u; ++pi)
                GOPLOG("  plane %u: %llux%llu off %llu row %llu bpe %llu\n", pi,
                       ioSurfacePlaneWidth(surface, pi), ioSurfacePlaneHeight(surface, pi),
                       ioSurfacePlaneOffset(surface, pi), ioSurfacePlaneBytesPerRow(surface, pi),
                       ioSurfacePlaneBytesPerElement(surface, pi));
        }
        const bool useSurfacePixels = gpuFrameActive();
        gopcompose::FlipLayout layout{};
        if (useSurfacePixels) {
            const SurfacePlane plane0 = (format == gopcompose::kFormatBGRALossless && planes == 1)
                                            ? ioSurfacePlaneInfo(surface, 0)
                                            : SurfacePlane{};
            layout = gopcompose::surfacePixelsFlipLayout(
                format, plane0, ioSurfaceBaseOffset(surface), ioSurfaceBytesPerRow(surface),
                __atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE) != 0,
                fFlipUbwc && __atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE) > 0);
        } else {
            // Legacy NativeAdrenoMetalV2: plane 0 (and optional UBWC meta plane 1) for '&BGA'.
            const bool planar = format == gopcompose::kFormatBGRALossless && planes >= 1;
            const bool hasMeta = fFlipUbwc && format == gopcompose::kFormatBGRALossless && planes == 2;
            layout = gopcompose::flipLayout(
                format, planes, ioSurfaceBaseOffset(surface), ioSurfaceBytesPerRow(surface), planar ? ioSurfacePlaneOffset(surface, 0) : 0,
                planar ? ioSurfacePlaneBytesPerRow(surface, 0) : 0, planar ? ioSurfacePlaneBytesPerElement(surface, 0) : 0,
                __atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE) != 0,
                hasMeta,
                hasMeta ? ioSurfacePlaneOffset(surface, 1) : 0,
                hasMeta ? ioSurfacePlaneBytesPerRow(surface, 1) : 0,
                hasMeta ? ioSurfacePlaneBytesPerElement(surface, 1) : 0);
        }
        ubwc = layout.ubwc;
        normalized = !ubwc && format == gopcompose::kFormatBGRALossless && layout.format == gopcompose::kFormatBGRA;
        request->surface = surface;
        request->memory = surfaceMem;
        request->offset = layout.offset;
        request->rowBytes = layout.rowBytes;
        request->width = ioSurfaceWidth(surface);
        request->height = ioSurfaceHeight(surface);
        if (geometry) {
            request->sourceX = geometry->source.x;
            request->sourceY = geometry->source.y;
            request->sourceWidth = geometry->source.w;
            request->sourceHeight = geometry->source.h;
        }
        if (ubwc) {
            request->flags |= kPianoDpuFlipFlagUbwc4;
            request->metaOffset = layout.metaOffset;
            request->metaRowBytes = layout.metaRowBytes;
        }
        request->format = layout.format;
        request->planes = ubwc ? 2u : planes;
        if (!useSurfacePixels && !ubwc && fGpuUbwcSymbol && surfaceMem && fFlipUbwc &&
            __atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE) > 0 &&
            (format == gopcompose::kFormatBGRALossless || format == gopcompose::kFormatBGRA)) {
            IOService *gpu = ensureGpu(true);
            if (gpu) {
                const uint64_t anchorPa = lookupOrWireAnchorPa(surface, surfaceMem);
                if (anchorPa) {
                    MuyuGpuUbwcQuery q{};
                    q.anchorPa = anchorPa;
                    if (gpu->callPlatformFunction(fGpuUbwcSymbol, false, &q, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
                        q.found) {
                        const uint64_t alignedH = request->height <= 8192u ? ((request->height + 15u) & ~15ull) : 0ull;
                        const uint64_t expectedDataBytes = alignedH ? (((uint64_t(q.pixelPitch) * alignedH) + 4095ull) & ~4095ull) : 0ull;
                        const bool alignOk = alignedH != 0 &&
                                             (q.pixelOffset % 4096u) == 0 &&
                                             q.pixelPitch >= 256u && (q.pixelPitch % 256u) == 0 && q.pixelPitch <= 0xffffu &&
                                             q.flagPitch >= 64u && (q.flagPitch % 64u) == 0 && q.flagPitch <= 0xffffu &&
                                             q.totalBytes > q.pixelOffset &&
                                             expectedDataBytes <= uint64_t(q.totalBytes) - q.pixelOffset &&
                                             gopcompose::taggedPitchMatches(format, request->width, request->rowBytes, q.pixelPitch);
                        IOMemoryDescriptor *compMd = q.companion
                            ? OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(q.companion))
                            : nullptr;
                        if (q.companion) {
                            if (alignOk && compMd && compMd->getLength() >= q.totalBytes) {
                                ubwcCompanion = compMd; // retained by lookup; released after flip call
                                request->surface = compMd;
                                request->memory = compMd;
                                request->offset = q.pixelOffset;
                                request->rowBytes = q.pixelPitch;
                                request->metaOffset = 0;
                                request->metaRowBytes = q.flagPitch;
                                request->planes = 2;
                                request->format = gopcompose::kFormatBGRA;
                                request->flags |= kPianoDpuFlipFlagUbwc4;
                                ubwc = true;
                                normalized = false;
                            } else {
                                static_cast<OSObject *>(q.companion)->release();
                            }
                        } else if (alignOk && surfaceMem->getLength() >= q.totalBytes) {
                            request->surface = surface;
                            request->memory = surfaceMem;
                            request->offset = q.pixelOffset;
                            request->rowBytes = q.pixelPitch;
                            request->metaOffset = 0;
                            request->metaRowBytes = q.flagPitch;
                            request->planes = 2;
                            request->format = gopcompose::kFormatBGRA;
                            request->flags |= kPianoDpuFlipFlagUbwc4;
                            ubwc = true;
                            normalized = false;
                        }
                    }
                }
            }
        }
        request->copyUs = fCopies ? static_cast<uint32_t>(fCopyNs / fCopies / 1000) : 0;
        if (contentOverlay && contentOverlay->surface && fMultiLayerMode) {
            IOSurface *ovSurf = contentOverlay->surface;
            IOMemoryDescriptor *ovMem = ioSurfaceMemory(ovSurf);
            const uint32_t ovFmt = ioSurfacePixelFormat(ovSurf);
            const uint32_t ovPlanes = ioSurfacePlaneCount(ovSurf);
            // hasGpuUbwcCompanion() checks isSurfacePixelsCompressed() when TurnipMetal GpuFrame is active
            // and queries MuyuGpu UBWC companions on NativeAdrenoMetalV2 (allowing linear '&BGA' overlays).
            const bool ovUbwc = hasGpuUbwcCompanion(ovSurf);
            const gopcompose::CursorLayout ovLayout = gopcompose::cursorLayout(
                ovFmt, ovPlanes, ioSurfaceBaseOffset(ovSurf), ioSurfaceBytesPerRow(ovSurf),
                ovPlanes == 1 ? ioSurfacePlaneOffset(ovSurf, 0) : 0,
                ovPlanes == 1 ? ioSurfacePlaneBytesPerRow(ovSurf, 0) : 0,
                ovPlanes == 1 ? ioSurfacePlaneBytesPerElement(ovSurf, 0) : 0);
            const uint64_t ovW = ioSurfaceWidth(ovSurf), ovH = ioSurfaceHeight(ovSurf);
            gopcompose::BaseGeometry ovGeom = contentOverlay->geometry;
            if (ovGeom.source.empty())
                ovGeom.source = gopcompose::panelRect(uint32_t(ovW), uint32_t(ovH));
            if (ovGeom.destination.empty())
                ovGeom.destination = gopcompose::panelRect(uint32_t(ovW), uint32_t(ovH));
            if (!ovMem || ovUbwc || !ovLayout.ok ||
                ovGeom.source.w != ovGeom.destination.w || ovGeom.source.h != ovGeom.destination.h) {
                fOverlayRefusals++;
                if (fOverlayRefusals <= 8)
                    GOPLOG("hw-overlay layout refused: %llux%llu fmt %#x planes %u ubwc=%u src(%d,%d %dx%d) dst(%d,%d %dx%d)\n",
                           ovW, ovH, ovFmt, ovPlanes, unsigned(ovUbwc),
                           ovGeom.source.x, ovGeom.source.y, ovGeom.source.w, ovGeom.source.h,
                           ovGeom.destination.x, ovGeom.destination.y, ovGeom.destination.w, ovGeom.destination.h);
                if (ubwcCompanion)
                    ubwcCompanion->release();
                return false;
            }
            request->flags |= kPianoDpuFlipFlagOverlayPresent;
            request->overlaySurface = ovSurf;
            request->overlayMemory = ovMem;
            request->overlayOffset = ovLayout.offset;
            request->overlayRowBytes = static_cast<uint32_t>(ovLayout.rowBytes);
            request->overlayWidth = static_cast<uint32_t>(ovW);
            request->overlayHeight = static_cast<uint32_t>(ovH);
            request->overlayFormat = ovLayout.format;
            request->overlayPlanes = 1u;
            request->overlaySrcX = ovGeom.source.x;
            request->overlaySrcY = ovGeom.source.y;
            request->overlaySrcW = ovGeom.source.w;
            request->overlaySrcH = ovGeom.source.h;
            request->overlayDstX = ovGeom.destination.x;
            request->overlayDstY = ovGeom.destination.y;
            request->overlayDstW = ovGeom.destination.w;
            request->overlayDstH = ovGeom.destination.h;
        }
        if (cursor && cursor->pointer && !cursor->pointer->onPanel.empty() && fHwCursorMode) {
            const Pointer &p = *cursor->pointer;
            if (p.scaled) {
                fCursorFlipRequests++;
                request->flags |= kPianoDpuFlipFlagCursorPresent;
                request->cursorSurface = p.scaled;
                request->cursorMemory = p.scaled;
                request->cursorOffset = 0;
                request->cursorRowBytes = kPointerMax * 4;
                request->cursorWidth = static_cast<uint32_t>(p.overlay.glyph.w);
                request->cursorHeight = static_cast<uint32_t>(p.overlay.glyph.h);
                request->cursorSrcX = p.onPanel.x - p.overlay.x;
                request->cursorSrcY = p.onPanel.y - p.overlay.y;
                request->cursorSrcW = p.onPanel.w;
                request->cursorSrcH = p.onPanel.h;
                request->cursorDstX = p.onPanel.x;
                request->cursorDstY = p.onPanel.y;
            } else if (p.surface) {
                const uint32_t cFmt = ioSurfacePixelFormat(p.surface);
                const uint32_t cPlanes = ioSurfacePlaneCount(p.surface);
                const gopcompose::CursorLayout cl = gopcompose::cursorLayout(
                    cFmt, cPlanes, ioSurfaceBaseOffset(p.surface), ioSurfaceBytesPerRow(p.surface),
                    cPlanes == 1 ? ioSurfacePlaneOffset(p.surface, 0) : 0,
                    cPlanes == 1 ? ioSurfacePlaneBytesPerRow(p.surface, 0) : 0,
                    cPlanes == 1 ? ioSurfacePlaneBytesPerElement(p.surface, 0) : 0);
                if (!cl.ok) {
                    fHwCursorRefusals++;
                    if (fHwCursorRefusals <= 8)
                        GOPLOG("hw-cursor layout refused: %llux%llu fmt %#x planes %u row %llu off %llu\n",
                               ioSurfaceWidth(p.surface), ioSurfaceHeight(p.surface), cFmt, cPlanes,
                               ioSurfaceBytesPerRow(p.surface), ioSurfaceBaseOffset(p.surface));
                    if (ubwcCompanion)
                        ubwcCompanion->release();
                    return false;
                }
                fCursorFlipRequests++;
                request->flags |= kPianoDpuFlipFlagCursorPresent;
                request->cursorSurface = p.surface;
                request->cursorMemory = ioSurfaceMemory(p.surface);
                request->cursorOffset = cl.offset;
                request->cursorRowBytes = static_cast<uint32_t>(cl.rowBytes);
                request->cursorWidth = static_cast<uint32_t>(ioSurfaceWidth(p.surface));
                request->cursorHeight = static_cast<uint32_t>(ioSurfaceHeight(p.surface));
                request->cursorSrcX = p.onPanel.x - p.overlay.x;
                request->cursorSrcY = p.onPanel.y - p.overlay.y;
                request->cursorSrcW = p.onPanel.w;
                request->cursorSrcH = p.onPanel.h;
                request->cursorDstX = p.onPanel.x;
                request->cursorDstY = p.onPanel.y;
            }
        }
        if (normalized && !fLosslessLayoutLogged) {
            fLosslessLayoutLogged = true;
            GOPLOG("flip '&BGA': plane 0 offset %llu row %llu, 4-byte pixels -> 'BGRA' request (linear; no decode, no copy)\n",
                  request->offset, request->rowBytes);
        }
        if (ubwc && !fUbwcLayoutLogged) {
            fUbwcLayoutLogged = true;
            GOPLOG("flip '&BGA' UBWC4: data off %llu row %llu, meta off %llu row %u -> 'BGRA' request\n",
                   request->offset, request->rowBytes, request->metaOffset, request->metaRowBytes);
        }
    } else {
        clearAnchorCache();
    }
    void *handoff = producerComplete ? reinterpret_cast<void *>(kPianoDpuFlipProducerComplete) : nullptr;
    const IOReturn flipCallSt = fDpu->callPlatformFunction(fDpuFlipSymbol, false, request, handoff, nullptr, nullptr);
    if (ubwcCompanion)
        ubwcCompanion->release();
    if (flipCallSt != kIOReturnSuccess)
        return false;
    static unsigned refusals;
    if (surface && request->result != kPianoDpuFlipShown) {
        const bool fatalDpu = pianoDpuFlipIsFatalForUbwc(request->result, ubwc);
        if (fatalDpu) {
            clearAnchorCache();
            if (__atomic_exchange_n(&gOpd2404DpuUbwcScanout, 0, __ATOMIC_ACQ_REL) != 0)
                GOPLOG("PianoDpu reverted (%s): disabled machdep.opd2404_dpu_ubwc_scanout -> 0\n",
                       pianoDpuFlipResultName(request->result));
        }
        const bool curReq = (request->flags & kPianoDpuFlipFlagCursorPresent) != 0;
        if (curReq) fHwCursorRefusals++;
        if (request->result == kPianoDpuFlipOverlayOff) {
            fOverlayRefusals++;
            __atomic_store_n(&fOverlayRuntimeDisabled, true, __ATOMIC_RELEASE);
        }
        if (refusals++ < 8)
            GOPLOG("flip refused (%s): %llux%llu row %llu format %#x%s%s; %s\n", pianoDpuFlipResultName(request->result),
                  request->width, request->height, request->rowBytes, request->format,
                  ubwc ? " (from '&BGA' UBWC4)" : normalized ? " (from '&BGA' plane 0)" : "",
                  curReq ? " [with hw-cursor]" : "",
                  request->result == kPianoDpuFlipUbwcTransient ? "kept previous frame" : "copied");
        if (curReq && fHwCursorRefusals <= 8)
            GOPLOG("  hw-cursor detail: %ux%u row %u off %llu src(%d,%d %dx%d) -> dst(%d,%d) res=%s\n",
                   request->cursorWidth, request->cursorHeight, request->cursorRowBytes, request->cursorOffset,
                   request->cursorSrcX, request->cursorSrcY, request->cursorSrcW, request->cursorSrcH,
                   request->cursorDstX, request->cursorDstY, pianoDpuFlipResultName(request->result));
    }
    if (normalized && request->result == kPianoDpuFlipShown)
        fLosslessFlips++;
    if (ubwc && request->result == kPianoDpuFlipShown)
        fUbwcFlips++;
    if ((request->outFlags & kPianoDpuFlipOutCursorShown) && request->result == kPianoDpuFlipShown)
        fHwCursorFlips++;
    if ((request->outFlags & kPianoDpuFlipOutOverlayShown) && request->result == kPianoDpuFlipShown)
        fOverlayFlips++;
    return request->result == kPianoDpuFlipShown;
}

// On the work loop: a job swaps wait for is done (their read of the surfaces they take off the screen is over; in flip mode their state
// is on the panel), or the panel woke. The swaps it covers complete in the order they were programmed, then the queue is taken again.
void NativeGopDisplay::jobDoneAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    IOLockLock(display->fCopyLock);
    const bool wake = display->fPanelPower.wakeComplete;
    display->fPanelPower.wakeComplete = false;
    bool lightNow = false;
    gopcompose::WakeBacklightGate::Reason lightReason = gopcompose::WakeBacklightGate::Reason::None;
    uint64_t armedAbs = 0;
    const bool canLight = display->fPanelPower.canPresent() && !display->fCopyStop;
    if (display->fPacing)
        lightNow = display->fPacing->wakeBacklightGate.takePendingLight(canLight, &lightReason, &armedAbs);
    const bool gateHolding = display->fPacing && display->fPacing->wakeBacklightGate.shouldDeferBacklight();
    IOLockUnlock(display->fCopyLock);
    if (wake) {
        if (canLight) {
            display->publishDisplayPower(true);
            if (display->fBacklightCallout && !display->fPacing)
                display->backlightCallout(true);
            else if (display->fBacklightCallout && gateHolding)
                IOLog("%s: post-wake backlight gated waiting for first latched flip (200 ms timeout)\n",
                      display->fExternal ? "NativeGopDisplay-ext" : "NativeGopDisplay");
        } else {
            IOLog("%s: wake completion suppressed: panel still needs wake; keeping backlight off\n",
                  display->fExternal ? "NativeGopDisplay-ext" : "NativeGopDisplay");
        }
    }
    if (lightNow && display->fBacklightCallout) {
        uint64_t waitedNs = 0;
        if (armedAbs) {
            const uint64_t nowAbs = mach_absolute_time();
            if (nowAbs > armedAbs)
                absolutetime_to_nanoseconds(nowAbs - armedAbs, &waitedNs);
        }
        IOLog("%s: post-wake backlight on (%s, waited=%llu us)\n",
              display->fExternal ? "NativeGopDisplay-ext" : "NativeGopDisplay",
              gopcompose::WakeBacklightGate::reasonName(lightReason),
              (unsigned long long)(waitedNs / 1000ull));
        display->backlightCallout(true);
    }
    const bool completed = display->completeInFlight();
    if (!display->fExternal && display->fScanoutSwapID &&
        __atomic_load_n(&display->fDeferRelbuf, __ATOMIC_ACQUIRE) == 0)
        display->flushScanoutSwap(mach_absolute_time());
    if (completed || wake)
        display->swap_begin_gated();
}

bool NativeGopDisplay::completeInFlight()
{
    if (!fInFlight)
        return false;
    bool completed = false;
    for (;;) {
        IOLockLock(fCopyLock);
        const uint64_t done = fDoneSerial;
        const uint64_t cursorShown = fCursorSerial;
        const uint64_t baseLatchedSerial = fLastBaseFlipLatchedSerial;
        const uint64_t bootBackSerial = fLastBootBackSerial;
        InFlightQueue::Entry e;
        const bool popped = fInFlight->popDone(done, cursorShown, &e);
        IOLockUnlock(fCopyLock);
        if (!popped)
            break;
        completed = true;
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - e.start, &waited);
        fDeferred++;
        fDeferNs += waited;
        if (waited > fDeferMaxNs)
            fDeferMaxNs = waited;
        const uint64_t latchSerial = __atomic_load_n(&fLastLatchSerial, __ATOMIC_ACQUIRE);
        const uint64_t latchAbs = (!fExternal && latchSerial && e.serial <= latchSerial)
                                      ? __atomic_load_n(&fLastLatchAbs, __ATOMIC_ACQUIRE)
                                      : 0ull;
        const bool deferRelbuf = !fExternal && __atomic_load_n(&fDeferRelbuf, __ATOMIC_ACQUIRE) != 0;
        const bool flipLatched = deferRelbuf && !e.cursor && baseLatchedSerial != 0 && e.serial == baseLatchedSerial;
        const bool bootBacked = !fExternal && bootBackSerial != 0 && e.serial <= bootBackSerial;
        if (IOLock *const waitLock = __atomic_load_n(&fSwapWaitLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(waitLock);
            if (fPacing) {
                fPacing->swapTimeline.setDeferRelbuf(deferRelbuf);
                if (flipLatched)
                    fPacing->swapTimeline.setActiveScanout(e.id);
                else if (bootBacked || !deferRelbuf)
                    fPacing->swapTimeline.setActiveScanout(0);
                if (fSwapWaitActive != 0)
                    thread_wakeup(reinterpret_cast<event_t>(&fPacing->swapTimeline));
            }
            IOLockUnlock(waitLock);
        }
        fPendingRelbufAbs = latchAbs;
        fPendingFlipLatched = flipLatched;
        fPendingBootBack = bootBacked;
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = e.swap;
        swap_complete_gated();
        fPendingRelbufAbs = 0;
        fPendingFlipLatched = false;
        fPendingBootBack = false;
        IOLockLock(fCopyLock);
        fWaitSerial = fInFlight->empty() ? 0 : fInFlight->front().serial;
        if (bootBacked && fInFlight->empty() && fLastBootBackSerial == bootBackSerial)
            fLastBootBackSerial = 0;
        IOLockUnlock(fCopyLock);
    }
    __atomic_store_n(&fInFlightCount, fInFlight->count, __ATOMIC_RELEASE);
    if (completed && fInFlight->empty())
        fPipe.swapDone(__atomic_load_n(&fLastFlipped, __ATOMIC_ACQUIRE));
    return completed;
}

void NativeGopDisplay::retainJob(const Job &job)
{
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->retain();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->retain();
    if (job.contentOverlay)
        reinterpret_cast<const OSObject *>(job.contentOverlay)->retain();
}

void NativeGopDisplay::releaseJob(const Job &job)
{
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->release();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->release();
    if (job.contentOverlay)
        reinterpret_cast<const OSObject *>(job.contentOverlay)->release();
}

// A refresh job (the work loop): dropped when a swap's job waits (that one draws a newer state anyway).
void NativeGopDisplay::queueRefresh(const Job &job)
{
    retainJob(job);
    Job displaced;
    IOLockLock(fCopyLock);
    const gopcompose::Offer result = gopcompose::offer(fSlot, job, &displaced);
    if (result == gopcompose::Offer::Taken)
        fCopyRequestTime = mach_absolute_time();
    if (result != gopcompose::Offer::Dropped)
        IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    if (result == gopcompose::Offer::Dropped)
        releaseJob(job);
    else if (result == gopcompose::Offer::Merged)
        releaseJob(displaced);
}

static void fourcc(uint32_t format, char code[5])
{
    for (unsigned i = 0; i < 4; i++) {
        const char c = static_cast<char>(format >> (24 - 8 * i));
        code[i] = c >= 32 && c < 127 ? c : '?';
    }
    code[4] = 0;
}

// Each new combination of layers and each new kind of layer (its index, size and format, or off), once a boot (the first kLayerKinds).
void NativeGopDisplay::noteLayers(const gopcompose::SwapLayers &swap, uint32_t swapID)
{
    if (!(fMasksSeen >> swap.mask & 1)) {
        fMasksSeen |= 1u << swap.mask;
        GOPLOG("swap layers %#x first seen (swap %u)\n", swap.mask, swapID);
    }
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        if (!(swap.mask >> layer & 1))
            continue;
        IOSurface *surface = static_cast<IOSurface *>(const_cast<void *>(swap.surface[layer]));
        LayerKind kind = {layer, 0, 0, 0, !surface};
        if (surface) {
            kind.width = static_cast<uint32_t>(ioSurfaceWidth(surface));
            kind.height = static_cast<uint32_t>(ioSurfaceHeight(surface));
            kind.format = ioSurfacePixelFormat(surface);
        }
        bool seen = false;
        for (unsigned i = 0; i < fKindCount && i < kLayerKinds && !seen; i++)
            seen = fKinds[i].layer == kind.layer && fKinds[i].off == kind.off && fKinds[i].width == kind.width &&
                   fKinds[i].height == kind.height && fKinds[i].format == kind.format;
        if (seen)
            continue;
        if (fKindCount >= kLayerKinds) {
            if (fKindCount++ == kLayerKinds)
                GOPLOG("more than %u kinds of layers: the others are not logged\n", kLayerKinds);
            continue;
        }
        fKinds[fKindCount++] = kind;
        char code[5];
        fourcc(kind.format, code);
        if (kind.off)
            GOPLOG("layer %u off (swap %u)%s\n", layer, swapID,
                   layer == 0 ? ": no frame, the panel shows black (the cursor still drawn)" : layer == 1 ? ": the cursor hidden" : "");
        else if (layer == 0)
            GOPLOG("layer 0: %ux%u '%s' (swap %u): the frame, composed at (0, 0)\n", kind.width, kind.height, code, swapID);
        else if (layer == 1)
            GOPLOG("layer 1: %ux%u '%s' at (%d, %d) (swap %u): the cursor, %s\n", kind.width, kind.height, code,
                   swap.cursor.destination.x, swap.cursor.destination.y, swapID,
                   !fCursorMode ? "not drawn (native-gop-display-cursor=0)"
                   : kind.format != gopcompose::kFormatBGRA ? "not drawn (only 'BGRA' is blended)"
                                                            : "blended over the frame at that origin (premultiplied alpha)");
        else
            GOPLOG("layer %u: %ux%u '%s' (swap %u): not composed (no position is known for layers 2 and 3)\n", layer, kind.width,
                   kind.height, code, swapID);
    }
}

static void invalidateRows(const gopcompose::RowSource &source, int64_t x0, int64_t x1, int64_t y0, int64_t y1);

// Layer 1 for a job (the copy thread): its glyph rectangle (IOSurface's origin and extents; the whole surface with
// native-gop-display-cursor=2 or when the words are not consistent) where WindowServer puts it, at the size it gives it.
// Nothing on the panel: no cursor, the cursor off, not a valid BGRA cursor layout.
NativeGopDisplay::Pointer NativeGopDisplay::pointerOf(const Job &job)
{
    Pointer p;
    IOSurface *surface = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    if (!surface || !fCursorMode)
        return p;
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    const uint32_t planes = ioSurfacePlaneCount(surface);
    const gopcompose::CursorLayout cl = gopcompose::cursorLayout(
        ioSurfacePixelFormat(surface), planes, ioSurfaceBaseOffset(surface), ioSurfaceBytesPerRow(surface),
        planes == 1 ? ioSurfacePlaneOffset(surface, 0) : 0,
        planes == 1 ? ioSurfacePlaneBytesPerRow(surface, 0) : 0,
        planes == 1 ? ioSurfacePlaneBytesPerElement(surface, 0) : 0);
    if (!cl.ok || !width || !height || width > 16384 || height > 16384)
        return p;
    IOSurfaceOriginAndExtents extents = {};
    if (fCursorMode == 1)
        extents = ioSurfaceOriginAndExtents(surface);
    const auto geometry = gopscale::cursorGeometry(job.cursor, uint32_t(width), uint32_t(height));
    gopcompose::Overlay &o = p.overlay;
    p.surface = surface;
    o.visible = true;
    o.x = geometry.destination.x - geometry.source.x;
    o.y = geometry.destination.y - geometry.source.y;
    o.glyph = gopcompose::glyphRect(uint32_t(width), uint32_t(height), fCursorMode == 1 ? extents.words : nullptr);
    gopcompose::hotSpot(extents.words, &o.hotX, &o.hotY);
    const Rect glyph = o.glyph;
    if (!gopscale::sameSize(geometry))
        scalePointer(p, geometry, job.overlayChanged);
    p.onPanel = gopcompose::overlayOnPanel(o, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    if ((width != fGlyphW || height != fGlyphH || !(glyph == fGlyphLogged)) && fCursorLogs < 8) {   // the first few shapes
        fCursorLogs++;
        fGlyphW = uint32_t(width);
        fGlyphH = uint32_t(height);
        fGlyphLogged = glyph;
        GOPLOG("cursor: surface %llux%llu, glyph %d,%d %dx%d, hot spot (%d, %d) (origin-and-extents words %u %u %u %u %u %u); its "
               "%d,%d %dx%d at %d,%d %dx%d on the panel\n", width, height, glyph.x, glyph.y, glyph.w, glyph.h, o.hotX, o.hotY,
               extents.words[0], extents.words[1], extents.words[2], extents.words[3], extents.words[4], extents.words[5],
               geometry.source.x, geometry.source.y, geometry.source.w, geometry.source.h,
               geometry.destination.x, geometry.destination.y, geometry.destination.w, geometry.destination.h);
    }
    return p;
}

// DPU 10.0.1 cursor pipes have no scaler (待对照 muyu 实时 FDT/厂商模块核实), so WindowServer's glyph is drawn at its panel
// size into a triple-buffered driver surface before hardware cursor or software compose reads it.
// Caches the scaled bitmap by (surface, glyph, source, dstSize, pixelHash) with a persistent row scratch buffer so pure
// cursor moves perform zero heap allocation and zero CPU bilinear rescaling while in-place cursor redraws miss cleanly.
void NativeGopDisplay::scalePointer(Pointer &p, const gopcompose::BaseGeometry &geometry, bool overlayChanged)
{
    const Rect part = gopscale::scaledGlyph(p.overlay.glyph, geometry);
    if (part.empty() || uint32_t(part.w) > kPointerMax || uint32_t(part.h) > kPointerMax)
        return;
    if (!overlayChanged && fPointerCache.matchesMeta(p.surface, p.overlay.glyph, geometry) &&
        fPointerCache.bufferIndex < kPointerBuffers && fPointers[fPointerCache.bufferIndex]) {
        p.scaled = fPointers[fPointerCache.bufferIndex];
        p.overlay.x = geometry.destination.x + fPointerCache.part.x;
        p.overlay.y = geometry.destination.y + fPointerCache.part.y;
        p.overlay.glyph = {0, 0, fPointerCache.part.w, fPointerCache.part.h};
        return;
    }
    gopcompose::RowSource rows;
    Mapped map = {};
    if (!openSource(p.surface, &rows, &map, false))
        return;
    if (map.cached) {
        const auto first = gopscale::axis(part.y, 0, geometry.destination.h, geometry.source.y, geometry.source.h);
        const auto last = gopscale::axis(int32_t(part.bottom() - 1), 0, geometry.destination.h, geometry.source.y, geometry.source.h);
        const int64_t y0 = first.lo < uint32_t(p.overlay.glyph.y) ? int64_t(first.lo) : int64_t(p.overlay.glyph.y);
        const int64_t y1 = int64_t(last.hi) + 1 > p.overlay.glyph.bottom() ? int64_t(last.hi) + 1 : p.overlay.glyph.bottom();
        invalidateRows(rows, 0, rows.width, y0 < 0 ? 0 : y0, y1 > int64_t(rows.height) ? int64_t(rows.height) : y1);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    const uint64_t hash = gopscale::hashGlyphPixels(rows, p.overlay.glyph);
    if (fPointerCache.matchesPixels(p.surface, p.overlay.glyph, geometry, hash) &&
        fPointerCache.bufferIndex < kPointerBuffers && fPointers[fPointerCache.bufferIndex]) {
        p.scaled = fPointers[fPointerCache.bufferIndex];
        p.overlay.x = geometry.destination.x + fPointerCache.part.x;
        p.overlay.y = geometry.destination.y + fPointerCache.part.y;
        p.overlay.glyph = {0, 0, fPointerCache.part.w, fPointerCache.part.h};
        return;
    }
    const uint32_t bufIdx = fPointerNext;
    IOBufferMemoryDescriptor *&buffer = fPointers[bufIdx];
    if (!buffer)
        buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, kPointerMax * kPointerMax * 4, PAGE_SIZE);
    const uint64_t needScratch = uint64_t(rows.width) * 8;
    if (!buffer || !needScratch)
        return;
    if (needScratch > fPointerScratchBytes) {
        auto *grown = static_cast<uint32_t *>(IOMalloc(needScratch));
        if (!grown)
            return;
        if (fPointerScratch)
            IOFree(fPointerScratch, fPointerScratchBytes);
        fPointerScratch = grown;
        fPointerScratchBytes = needScratch;
    }
    gopscale::scaleGlyph(static_cast<uint32_t *>(buffer->getBytesNoCopy()), kPointerMax, part, p.overlay.glyph, rows, geometry, fPointerScratch);
    fPointerNext = (fPointerNext + 1) % kPointerBuffers;
    fPointerCache.store(p.surface, p.overlay.glyph, geometry, part, hash, bufIdx);
    p.scaled = buffer;
    p.overlay.x = geometry.destination.x + part.x;
    p.overlay.y = geometry.destination.y + part.y;
    p.overlay.glyph = {0, 0, part.w, part.h};
}

// One job on the copy thread, after its fence wait: whether it is drawn at all (GopCompose.h verdict: never a frame the GPU has not
// finished), the plan of what the panel shows (planJob), then a flip, a composition, or both (a refused flip is composed and the boot
// framebuffer put back).
void NativeGopDisplay::runJob(const Job &job, bool retired, bool covered, bool *flipped, bool *holdSlot,
                              bool *latchedOut, bool *fullCopiedOut,
                              bool *baseFlipLatchedOut, bool *bootBackedOut)
{
    *flipped = false;
    if (holdSlot)
        *holdSlot = false;
    if (latchedOut)
        *latchedOut = false;
    if (fullCopiedOut)
        *fullCopiedOut = false;
    if (baseFlipLatchedOut)
        *baseFlipLatchedOut = false;
    if (bootBackedOut)
        *bootBackedOut = false;
    if (job.kind == Job::kFull && !job.refresh)
        fFrameCovered = covered;
    if (!job.refresh) {   // the newest swap job's fence: what the panel's state needs
        fNeedFenced = job.fenced;
        fNeedFence = job.fence;
    }
    const bool panelFinished = !fNeedFenced || (job.refresh ? (gpuFrameActive() ? retired : gpuRetired(fNeedFence)) : retired);
    switch (gopcompose::verdict(job, retired, fRefreshPolicy, fFrameCovered, panelFinished)) {
    case gopcompose::Verdict::NotNeeded:
        fRefreshSkipped++;   // the GPU had finished the frame before its copy read it; the last refresh still runs
        return;
    case gopcompose::Verdict::Unfinished: { // the previous composition stays on the panel; the ticks retry (swap_begin_gated)
        ++fUnfinishedTotal;
        setProperty("frames-unfinished", fUnfinishedTotal, 64);
        bool bootBack = false, preserved = false;
        if (!job.refresh) {
            fPanel.current = false;   // the next job composes the whole panel
            fUnfinishedJobs++;
            const Rect whole = gopcompose::panelRect(uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
            const gopcompose::UnfinishedBootBack fallback =
                gopcompose::unfinishedBootBack(fPanel, job.refresh, fFlippedSurface, fFlippedGeometry, whole, fFlippedUbwc);
            bootBack = fallback.bootBack;
            if (fallback.bootBack) {  // flip mode: the swap completes only once the boot framebuffer latched back
                if (fallback.preserve)
                    compose(fallback.plan, fallback.job, fFlippedSurface, Pointer{}, &preserved);
                PianoDpuFlipRequest request;
                const bool bootOk = dpuFlip(nullptr, &request);
                if (bootOk) {
                    if (bootBackedOut)
                        *bootBackedOut = true;
                    setFlippedSurface(nullptr, {});
                    fPanel.flipped = false;
                    fPanel.cursor = Rect();
                    GOPLOG("flip mode: the boot framebuffer (%s) is back until the GPU finishes the frame\n",
                           preserved ? "last flipped frame copied" : "an older frame");
                } else if (gopcompose::shouldHoldSwapSlot(fPanel.flipped, job.base != nullptr, fFlippedSurface != nullptr, false)) {
                    if (holdSlot)
                        *holdSlot = true;
                    GOPLOG("flip mode: boot-back failed (%s) on unfinished frame; holding swap slot so scanned-out surface stays pinned\n",
                           pianoDpuFlipResultName(request.result));
                }
            }
            if (!gpuFrameActive()) {
                if (IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE))
                    if (fGpuTimeoutSymbol)
                        gpu->callPlatformFunction(fGpuTimeoutSymbol, false,
                                                  reinterpret_cast<void *>(uintptr_t(job.fence)),
                                                  reinterpret_cast<void *>(uintptr_t(fGpuFenceWaitMs)),
                                                  nullptr, nullptr);
            }
            static unsigned undrawn;
            if (++undrawn <= 8 || undrawn % 100 == 0)
                GOPLOG("the GPU had not finished %s after %u ms (fence %u): not copied, the previous frame stays; retried at the next "
                       "ticks (%u so far)\n", job.kind == Job::kFull ? "a frame" : "the frame under a cursor move", fGpuFenceWaitMs,
                       job.fence, undrawn);
        }
        erhaiTrace(fTrace, kErhaiTraceUnfinished, uint32_t(job.content), job.refresh ? fNeedFence : job.fence,
                   (job.refresh ? 1u : 0u) | (bootBack ? 2u : 0u) | (preserved ? 4u : 0u) |
                   (uint32_t(fUnfinishedTotal) << 8));
        __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
        return;
    }
    case gopcompose::Verdict::Draw:
        break;
    }
    IOSurface *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    const Pointer pointer = pointerOf(job);
    const gopcompose::Overlay &o = pointer.overlay;
    const Rect &onPanel = pointer.onPanel;
    const uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    const Rect whole = gopcompose::panelRect(width, height);
    const auto geometry = base ? gopscale::resolve(job.geometry, uint32_t(ioSurfaceWidth(base)), uint32_t(ioSurfaceHeight(base)), width, height)
                               : gopcompose::BaseGeometry{};
    const bool scaled = base && !gopscale::identity(geometry, uint32_t(ioSurfaceWidth(base)), uint32_t(ioSurfaceHeight(base)), width, height);
    // Damage (§5c): only for a frame the GPU's fence covered (a refresh: the frame on screen was), never once an audit failed, and not
    // when the periodic whole composition is due.
    const uint64_t jobStart = mach_absolute_time();
    bool fullDue = false;
    if (fDamageFullS && fLastFullCompose) {
        uint64_t period = 0;
        nanoseconds_to_absolutetime(uint64_t(fDamageFullS) * 1000000000ull, &period);
        fullDue = jobStart - fLastFullCompose >= period;
    }
    const bool frameCovered = job.refresh ? fFrameCovered : covered;
    const gopcompose::BaseGeometry flipGeometry = base ? geometry
        : (fPanel.flipped && fFlippedSurface ? fFlippedGeometry : gopcompose::BaseGeometry{});
    const bool flipScaled = base ? scaled
        : (fPanel.flipped && fFlippedSurface &&
           !gopscale::identity(flipGeometry, uint32_t(ioSurfaceWidth(fFlippedSurface)),
                               uint32_t(ioSurfaceHeight(fFlippedSurface)), width, height));
    gopcompose::Plan plan = gopscale::plan(fPanel, job, flipScaled ? flipGeometry : geometry, onPanel, whole,
                                           base ? scaled : flipScaled, fFlipMode,
                                           __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE),
                                           gopcompose::damageAllowed(fDamageMode && !fDamageAuditOff, frameCovered, fullDue),
                                           fHwCursorMode);
    const uint32_t modeGen = __atomic_load_n(&fModeSwitchGen, __ATOMIC_ACQUIRE);
    const bool modeChanged = modeGen != fSeenModeSwitchGen;
    PianoDpuFlipRequest request{};
    bool copied = false, latched = false, cursorReuseFlip = false;
    if (plan.tryFlip) {
        IOSurface *flipBase = base ? base : fFlippedSurface;
        IOSurface *contentOv = static_cast<IOSurface *>(const_cast<void *>(job.contentOverlay));
        const CursorFlipInfo cursorInfo{&pointer};
        const OverlayFlipInfo overlayInfo{contentOv, job.contentOverlayGeom};
        const bool tryOverlay = fMultiLayerMode && contentOv != nullptr &&
                                !__atomic_load_n(&fOverlayRuntimeDisabled, __ATOMIC_ACQUIRE);
        cursorReuseFlip = gopcompose::shouldCursorOnlyReuse(modeChanged, job, flipBase, fFlippedSurface, fFlippedOverlay);
        erhaiTrace(fTrace, kErhaiTraceFlipRequest, uint32_t(job.content));
        bool flipOk = flipBase && dpuFlip(flipBase, &request, base ? frameCovered : true,
                                          flipScaled ? &flipGeometry : nullptr,
                                          fHwCursorMode ? &cursorInfo : nullptr,
                                          cursorReuseFlip,
                                          tryOverlay ? &overlayInfo : nullptr);
        // Runtime rollback (machdep.piano_dpu_multilayer=0 -> kPianoDpuFlipOverlayOff): retry 2-layer cleanly
        // (base + cursor, unstaging DMA1/DMA2) instead of hitting bootBackAndSkip -> dpuFlip(nullptr) boot-FB flash.
        if (!flipOk && tryOverlay && flipBase && request.result == kPianoDpuFlipOverlayOff) {
            PianoDpuFlipRequest retryReq{};
            if (dpuFlip(flipBase, &retryReq, base ? frameCovered : true,
                        flipScaled ? &flipGeometry : nullptr,
                        fHwCursorMode ? &cursorInfo : nullptr,
                        /*cursorOnlyReuse=*/false,
                        /*contentOverlay=*/nullptr)) {
                request = retryReq;
                flipOk = true;
                cursorReuseFlip = false;
            }
        }
        erhaiTrace(fTrace, kErhaiTraceFlipDone, uint32_t(job.content), request.result | (request.latched ? 1u << 16 : 0u),
                   request.latchUs);
        ERHAI_TRACE(fTrace, kErhaiTraceFlipWork, uint32_t(job.content), request.workUs,
                    (request.result & 0xffffu) | (request.latched ? 1u << 16 : 0u) |
                        ((request.flags & kPianoDpuFlipFlagUbwc4) ? 1u << 17 : 0u) |
                        ((request.outFlags & kPianoDpuFlipOutCursorShown) ? 1u << 18 : 0u) |
                        ((request.outFlags & kPianoDpuFlipOutOverlayShown) ? 1u << 19 : 0u));
        if (flipOk) {
            *flipped = true;
            latched = request.latched != 0;
            fFlips++;
            if (modeChanged)
                fSeenModeSwitchGen = modeGen;
            if (base)
                setFlippedSurface(base, geometry, (request.flags & kPianoDpuFlipFlagUbwc4) != 0);
            setFlippedOverlay((request.outFlags & kPianoDpuFlipOutOverlayShown) ? contentOv : nullptr,
                              job.contentOverlayGeom);
            if (flipScaled) {
                if (fHardwareScaledFrames < 8)
                    GOPLOG("scaled flip OK: %llux%llu src(%d,%d %dx%d) dst(%d,%d %dx%d) ubwc=%u cur=%u\n",
                           request.width, request.height,
                           geometry.source.x, geometry.source.y, geometry.source.w, geometry.source.h,
                           geometry.destination.x, geometry.destination.y, geometry.destination.w, geometry.destination.h,
                           (request.flags & kPianoDpuFlipFlagUbwc4) ? 1u : 0u,
                           (request.flags & kPianoDpuFlipFlagCursorPresent) ? 1u : 0u);
                setProperty("frames-dpu-scaled", ++fHardwareScaledFrames, 64);
            }
        } else if (flipScaled) {
            if (fHardwareScaleRefusals < 8)
                GOPLOG("scaled flip REFUSED: %llux%llu src(%d,%d %dx%d) dst(%d,%d %dx%d) res=%u flags=%#x\n",
                       request.width, request.height,
                       geometry.source.x, geometry.source.y, geometry.source.w, geometry.source.h,
                       geometry.destination.x, geometry.destination.y, geometry.destination.w, geometry.destination.h,
                       request.result, request.flags);
            setProperty("hardware-scale-refusals", ++fHardwareScaleRefusals, 64);
        }
    }
    if (fDamageMode && !*flipped && job.kind == Job::kFull && !job.refresh) {   // why a frame was composed whole, or that none of it was
        if (plan.full)
            ++*(job.frameAll ? &fWholeNoRegion : !frameCovered ? &fWholeUncovered : fullDue ? &fWholePeriodic : &fWholeOther);
        else if (plan.damage && !plan.count)
            fDamageNothing++;
    }
    IOSurface *composeBase = base ? base : (fPanel.flipped ? fFlippedSurface : nullptr);
    Job composeJob = job;
    if (!base && composeBase && flipScaled)
        composeJob.geometry = flipGeometry;
    const bool requestUbwc = !*flipped && (request.flags & kPianoDpuFlipFlagUbwc4);
    const bool flippedSurfaceUbwc = composeBase && composeBase == fFlippedSurface && fFlippedUbwc;
    const bool composeBaseUbwc = !*flipped && plan.count && composeBase &&
                                 !requestUbwc && !flippedSurfaceUbwc && hasGpuUbwcCompanion(composeBase);
    const bool composeBaseLayoutSafe = !composeBase ||
        gopcompose::cpuReadableBaseLayout(ioSurfacePixelFormat(composeBase),
                                          ioSurfacePlaneCount(composeBase),
                                          composeBaseUbwc);
    if (!*flipped && plan.count &&
        !gopcompose::cpuComposeBaseSafe(composeBase != nullptr, requestUbwc, flippedSurfaceUbwc,
                                        composeBaseLayoutSafe)) {
        const bool keptPrevSafeFrame = gopcompose::shouldKeepPrevSafeFrame(
            request.result == kPianoDpuFlipUbwcTransient,
            request.result == kPianoDpuFlipOverlayOff,
            fPanel.flipped, fFlippedSurface != nullptr);
        const auto skipAction = gopcompose::unsafeComposeAction(fPanel.flipped, base != nullptr,
                                                                fFlippedSurface != nullptr, keptPrevSafeFrame);
        bool bootBackOk = true;
        if (skipAction == gopcompose::UnsafeComposeAction::bootBackAndSkip) {
            PianoDpuFlipRequest bootReq{};
            bootBackOk = dpuFlip(nullptr, &bootReq);
            if (bootBackOk) {
                if (bootBackedOut)
                    *bootBackedOut = true;
                setFlippedSurface(nullptr, {});
                fPanel.flipped = false;
                fPanel.current = false;
                fPanel.cursor = Rect();
            } else if (holdSlot) {
                *holdSlot = gopcompose::shouldHoldSwapSlot(fPanel.flipped, base != nullptr, fFlippedSurface != nullptr, false);
            }
        } else if (!fPanel.flipped && base) {
            fPanel.current = false;
        }
        static unsigned unsafeComposeSkips;
        if (unsafeComposeSkips++ < 8 || unsafeComposeSkips % 100 == 0)
            GOPLOG("CPU composition skipped: base may be UBWC compressed (format %#x planes %u companion/reuse=%u flags=%#x); "
                   "no CPU read or write was attempted (action=%u bootBackOk=%u holdSlot=%u) "
                   "[tryFlip=%u scaled=%u flipScaled=%u kind=%u ref=%u jflip=%u pflip=%u hwCur=%u cur=%dx%d "
                   "src=%d,%d %dx%d dst=%d,%d %dx%d whole=%dx%d res=%u base=%u fSurf=%u]\n",
                   ioSurfacePixelFormat(composeBase), ioSurfacePlaneCount(composeBase),
                   (composeBase == fFlippedSurface && fFlippedUbwc) || composeBaseUbwc, request.flags,
                   unsigned(skipAction), unsigned(bootBackOk), unsigned(holdSlot && *holdSlot),
                   unsigned(plan.tryFlip), unsigned(scaled), unsigned(flipScaled),
                   unsigned(job.kind), unsigned(job.refresh), unsigned(job.flip),
                   unsigned(fPanel.flipped), unsigned(fHwCursorMode), onPanel.w, onPanel.h,
                   geometry.source.x, geometry.source.y, geometry.source.w, geometry.source.h,
                   geometry.destination.x, geometry.destination.y, geometry.destination.w, geometry.destination.h,
                   whole.w, whole.h, request.result,
                   unsigned(base != nullptr), unsigned(fFlippedSurface != nullptr));
        gopcompose::abortedJob(fPanel, plan, onPanel);
        return;
    }
    if (!*flipped && plan.count && compose(plan, composeJob, composeBase, pointer, &copied)) {   // a refresh a swap cut short
        fRefreshAborts++;
        gopcompose::abortedJob(fPanel, plan, onPanel);
        return;
    }
    if (fAuditFailedNow) {   // the region left out a pixel that changed: damage off, the whole panel now
        fAuditFailedNow = false;
        fDamageAuditOff = true;
        GOPLOG("damage: a frame's dirty region %d,%d %dx%d left out a change: panel (%d, %d) showed #%08x, the frame has #%08x (%u of "
               "%u points differ); damage copies off for this boot, the whole panel composed now (the cursor %d,%d %dx%d)\n",
               plan.frameRect.x, plan.frameRect.y, plan.frameRect.w, plan.frameRect.h, fAuditX, fAuditY, fAuditShown, fAuditWanted,
               fAuditBad, fAuditCount, onPanel.x, onPanel.y, onPanel.w, onPanel.h);
        plan = gopcompose::planJob(fPanel, job, onPanel, whole, false);
        if (compose(plan, job, base, pointer, &copied)) return;
    }
    if (!*flipped && plan.full && plan.count)
        fLastFullCompose = jobStart;
    if (!*flipped && plan.count) {
        if (plan.bootBack && (fDpu || fPanel.flipped)) { // Count the copy only after the boot target is back on the panel.
            if (!dpuFlip(nullptr, &request)) {
                if (gopcompose::shouldHoldSwapSlot(fPanel.flipped, base != nullptr, fFlippedSurface != nullptr, false) && holdSlot)
                    *holdSlot = true;
                gopcompose::abortedJob(fPanel, plan, onPanel);
                return;
            }
            if (bootBackedOut)
                *bootBackedOut = true;
            setFlippedSurface(nullptr, {});
        }
        if (job.flip && (plan.full || plan.damage) && !job.refresh) {
            fFlipCopies++;
            if (plan.cursorForced && !fCursorForced++)
                GOPLOG("flip mode: a cursor is on the panel: frames are composed into the boot framebuffer (the DPU has no cursor "
                       "pipe yet); flips resume once it hides\n");
        }
    }
    if (!onPanel.empty()) {
        fCursorX = o.x;
        fCursorY = o.y;
    }
    if (*flipped || (plan.count && plan.full)) {   // the panel shows the whole current state again
        __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
        if (modeChanged && !*flipped)
            fSeenModeSwitchGen = modeGen;
    }
    gopcompose::commitJob(fPanel, plan, *flipped, onPanel);
    if (latchedOut)
        *latchedOut = *flipped && latched;
    if (baseFlipLatchedOut)
        *baseFlipLatchedOut = *flipped && latched && !cursorReuseFlip && base != nullptr;
    if (fullCopiedOut)
        *fullCopiedOut = !*flipped && copied && plan.full && plan.count;
    // One count per content generation, including a previously unfinished frame's successful retry.
    // Refresh copies, a reshow without a latch, dropped jobs and failed/partial copies do not count.
    if (!fExternal && *flipped && !latched) {
        // Same-surface reshow: never let an older frame's latch timestamp cling to this swap.
        __atomic_store_n(&fLastLatchAbs, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&fLastLatchSerial, 0ull, __ATOMIC_RELEASE);
    }
    if (!fExternal && (latched || copied) && job.content && job.content != fPresentedContent) {
        // Keep the legacy Shown/relbuf ABI. Retain only the actual (possibly missing)
        // IRQ time. A refresh can succeed after an unfinished full job, so tag it separately.
        if (erhaiTraceOn(fTrace) && job.kind == Job::kFull) {
            const uint64_t hw = ((*flipped && latched) || (copied && plan.bootBack)) ? request.latchTimeAbs : 0;
            erhaiTraceSlow(fTrace, job.refresh ? kMuyuTracePanelRetry : kMuyuTracePanelFull,
                           uint32_t(job.content), uint32_t(hw), uint32_t(hw >> 32));
        }
        fPresentedContent = job.newestContent();
        uint64_t latchAbs = 0;
        if ((*flipped && latched && request.latchTimeAbs) || (copied && plan.bootBack && request.latchTimeAbs)) {
            latchAbs = request.latchTimeAbs;
        } else {
            const uint64_t hwVsyncAbs = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
            latchAbs = hwVsyncAbs ? hwVsyncAbs : mach_absolute_time();
        }
        recordPresented(job.content, job.serial, latched, latchAbs);
        // Flips signal the slices worker at latch. Copy fallback has no flip
        // callback: signal exactly once for a newly presented generation.
        if (copied && fDpuIdleCopies && fDpuSwapSymbol) {
            if (IOService *dpu = dpuService(false))
                dpu->callPlatformFunction(fDpuSwapSymbol, false, this, nullptr, nullptr, nullptr);
        }
    }
}

void NativeGopDisplay::recordPresented(uint64_t content, uint64_t serial, bool latched, uint64_t latchAbs)
{
    const uint64_t shown = fPresented + 1;
    __atomic_store_n(&fLastLatchAbs, latchAbs, __ATOMIC_RELEASE);
    __atomic_store_n(&fLastLatchSerial, serial, __ATOMIC_RELEASE);
    if (erhaiTraceOn(fTrace)) {
        const uint64_t meta = (uint64_t(uint32_t(content)) << 2) | (latched ? 2ull : 0ull) | 1ull;
        __atomic_store_n(&fPendingShownMeta, meta, __ATOMIC_RELEASE);
    }
    // Publish flips/copies before advancing fPresented so the work-loop thread reads consistent
    // monotonic totals (single-threaded setProperty prevents out-of-order IORegistry updates).
    if (latched) __atomic_store_n(&fPresentedFlips, fPresentedFlips + 1, __ATOMIC_RELEASE);
    else __atomic_store_n(&fPresentedCopies, fPresentedCopies + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&fPresented, shown, __ATOMIC_RELEASE);
}

IOService *NativeGopDisplay::ensureGpu(bool force)
{
    if (!force && !fGpuFences)
        return nullptr;
    IOService *found = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (found)
        return found;
    const uint64_t now = mach_absolute_time();
    uint64_t next = __atomic_load_n(&fGpuLookupNext, __ATOMIC_ACQUIRE);
    if (now < next)
        return nullptr;
    uint64_t second = 0;
    nanoseconds_to_absolutetime(1000000000ull, &second);
    if (!__atomic_compare_exchange_n(&fGpuLookupNext, &next, now + second, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return nullptr;
    OSDictionary *match = IOService::serviceMatching("MuyuGpu");
    IOService *gpu = match ? IOService::copyMatchingService(match) : nullptr;
    if (match)
        match->release();
    if (!gpu) {
        match = IOService::serviceMatching("PianoA830");
        gpu = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
    }
    if (!gpu)
        return nullptr;
    probeGpuFrame(gpu);
    if (!__atomic_compare_exchange_n(&fGpu, &found, gpu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        gpu->release();
        return found;
    }
    GOPLOG("GPU fences from %s: a swap's copy waits for the GPU work handed out before it (at most %u ms)\n",
           gpu->getName(), fGpuFenceWaitMs);
    return gpu;
}

void NativeGopDisplay::probeGpuFrame(IOService *gpu)
{
    if (!gpu || __atomic_load_n(&fGpuFrameMode, __ATOMIC_ACQUIRE) != 0u)
        return;
    static_assert(static_cast<int32_t>(kIOReturnUnsupported) == gopcompose::kIOReturnUnsupportedCode,
                  "kIOReturnUnsupported drift");
    static_assert(static_cast<int32_t>(kIOReturnTimeout) == gopcompose::kIOReturnTimeoutCode,
                  "kIOReturnTimeout drift");
    GpuFrame probe{{nullptr, nullptr}, mach_absolute_time(), 0, 0, 0, 0};
    IOReturn st = kIOReturnUnsupported;
    bool useAlias = false;
    if (fGpuFrameSymbol)
        st = gpu->callPlatformFunction(fGpuFrameSymbol, false, &probe, nullptr, nullptr, nullptr);
    if (st == kIOReturnUnsupported && fGpuFrameAliasSymbol) {
        st = gpu->callPlatformFunction(fGpuFrameAliasSymbol, false, &probe, nullptr, nullptr, nullptr);
        if (st != kIOReturnUnsupported)
            useAlias = true;
    }
    if (gopcompose::classifyGpuFrameStatus(int32_t(st)).active) {
        __atomic_store_n(&fGpuFrameUseAlias, useAlias ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&fGpuFrameMode, 1u, __ATOMIC_RELEASE);
        GOPLOG("GpuFrame sync active via %s (%s, st=%#x): direct copyLoop wait + SurfacePixels UBWC4\n",
               gpu->getName(), useAlias ? kGpuFrameFunctionAlias : kGpuFrameFunction, unsigned(st));
    } else {
        __atomic_store_n(&fGpuFrameMode, 2u, __ATOMIC_RELEASE);
        GOPLOG("GpuFrame unsupported by %s: keeping legacy surface-fences / muyu-gpu-ubwc path\n", gpu->getName());
    }
}

// The copy thread: wait directly in MuyuGpu (GpuFrame.h) for the GPU's writes of {job.base, job.overlay}
// and feed the display's VSync deadline into GPU DCVS. When HW cursor is active (piano-dpu-cursor=1),
// wakes 1 ms before each refresh so cursor updates keep latching asynchronously while a slow GPU frame
// renders (erhai PR #571). Returns *handled=false when legacy mode is active.
IOReturn NativeGopDisplay::waitGpuFrame(Job &job, uint32_t *fence, bool *handled, bool onFenceThread)
{
    *handled = false;
    if (!fGpuFences)
        return kIOReturnUnsupported;
    IOService *service = ensureGpu();
    if (!service || !gpuFrameActive())
        return kIOReturnUnsupported;
    const OSSymbol *sym = __atomic_load_n(&fGpuFrameUseAlias, __ATOMIC_ACQUIRE) ? fGpuFrameAliasSymbol : fGpuFrameSymbol;
    if (!sym)
        return kIOReturnUnsupported;
    if (fenceAbortRequested()) {
        *handled = true;
        *fence = job.fence;
        return kIOReturnAborted;
    }
    const uint64_t start = mach_absolute_time();
    uint64_t marginAbs = 0, flushAbs = 0, maxWaitAbs = 0, sliceAbs = 0;
    nanoseconds_to_absolutetime(500000ULL, &marginAbs);
    nanoseconds_to_absolutetime(1000000ULL, &flushAbs);
    nanoseconds_to_absolutetime(uint64_t(gopfence::kPowerAbortSliceMs) * 1000000ULL, &sliceAbs);
    if (fGpuFenceWaitMs)
        nanoseconds_to_absolutetime(uint64_t(fGpuFenceWaitMs) * 1000000ULL, &maxWaitAbs);
    const uint64_t hardDeadline =
        (fGpuFenceWaitMs && maxWaitAbs <= UINT64_MAX - start) ? (start + maxWaitAbs) : UINT64_MAX;
    const uint64_t period = effectivePeriodAbs();
    uint32_t lit[2] = {};
    for (unsigned i = 0; i < 2; ++i)
        if (const NativeGopDisplay *display = __atomic_load_n(&sDisplays[i], __ATOMIC_ACQUIRE))
            lit[i] = display->litHz();
    const bool timed = goprefresh::setsGpuClock(lit, displaySlot()) &&
                       !__atomic_exchange_n(&gFrameTimed, true, __ATOMIC_ACQUIRE);
    GpuFrame frame = {{job.base, job.overlay}, job.refresh ? start : hardDeadline,
                      timed ? goprefresh::fenceDeadlineAbs(start, __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE), period, marginAbs) : 0,
                      period, 0, 0};
    IOReturn status = kIOReturnUnsupported;
    if (fHwCursorMode && !job.refresh) {
        // Wait up to the full next VSync on firstWait so a cursor flip never steals VSync from a
        // tight window frame. Only wake flushAbs before subsequent VSyncs to push async cursor
        // updates after the GPU has actually missed a frame, strictly bounded by fGpuFenceWaitMs.
        bool firstWait = true;
        for (;;) {
            if (fenceAbortRequested()) {
                status = kIOReturnAborted;
                break;
            }
            frame.surfaces[0] = job.base;
            frame.surfaces[1] = job.overlay;
            const uint64_t waitNow = mach_absolute_time();
            const goprefresh::GpuFrameWaitStep step = goprefresh::planGpuFrameWaitStep(
                waitNow, __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE), period, flushAbs, hardDeadline, firstWait);
            if (step.expired) {
                status = kIOReturnTimeout;
                break;
            }
            const uint64_t sliceCap =
                (sliceAbs && sliceAbs <= UINT64_MAX - waitNow) ? (waitNow + sliceAbs) : UINT64_MAX;
            const bool cappedBySlice = step.deadlineAbs > sliceCap;
            frame.deadline = cappedBySlice ? sliceCap : step.deadlineAbs;
            status = service->callPlatformFunction(sym, false, &frame, nullptr, nullptr, nullptr);
            if (fenceAbortRequested()) {
                if (status == kIOReturnTimeout)
                    status = kIOReturnAborted;
                break;
            }
            if (status != kIOReturnTimeout)
                break;
            if (hardDeadline != UINT64_MAX && mach_absolute_time() >= hardDeadline)
                break;
            if (cappedBySlice)
                continue;
            if (firstWait) {
                firstWait = false;
                continue;
            }
            // Skip if preempted past the target vblank so dpuFlip doesn't block copyLoop for a whole extra period.
            const uint64_t cursorCutoff =
                step.deadlineAbs <= UINT64_MAX - flushAbs ? (step.deadlineAbs + flushAbs) : UINT64_MAX;
            if (step.allowCursorAfterTimeout && mach_absolute_time() < cursorCutoff) {
                if (onFenceThread) {
                    // Never overtake an in-flight Stage 1 frame (fFenceBusy) or queued handoff (fReadySlot)
                    // with a standalone kCursor job: completing N+1 ahead of N would release N's cursor
                    // surface early and snap the cursor backwards when N later runs runJob().
                    IOLockLock(fCopyLock);
                    if (gopcompose::canTakeStandaloneCursor2(fSlot, fFenceBusy, fReadySlot)) {
                        fPendingCursorOvertake = true;
                        IOLockWakeup(fCopyLock, &fReadySlot, true);
                    }
                    IOLockUnlock(fCopyLock);
                } else {
                    (void)showCursor(job);
                }
            }
        }
    } else if (job.refresh) {
        status = service->callPlatformFunction(sym, false, &frame, nullptr, nullptr, nullptr);
    } else {
        for (;;) {
            if (fenceAbortRequested()) {
                status = kIOReturnAborted;
                break;
            }
            const uint64_t waitNow = mach_absolute_time();
            if (hardDeadline != UINT64_MAX && waitNow >= hardDeadline) {
                status = kIOReturnTimeout;
                break;
            }
            const uint64_t sliceCap =
                (sliceAbs && sliceAbs <= UINT64_MAX - waitNow) ? (waitNow + sliceAbs) : UINT64_MAX;
            frame.surfaces[0] = job.base;
            frame.surfaces[1] = job.overlay;
            frame.deadline = sliceCap < hardDeadline ? sliceCap : hardDeadline;
            status = service->callPlatformFunction(sym, false, &frame, nullptr, nullptr, nullptr);
            if (fenceAbortRequested()) {
                if (status == kIOReturnTimeout)
                    status = kIOReturnAborted;
                break;
            }
            if (status != kIOReturnTimeout)
                break;
        }
    }
    if (timed)
        __atomic_store_n(&gFrameTimed, false, __ATOMIC_RELEASE);
    if (status == kIOReturnSuccess && job.contentOverlay && !fenceAbortRequested()) {
        GpuFrame ovFrame = {{job.contentOverlay, nullptr}, job.refresh ? start : hardDeadline, 0, period, 0, 0};
        if (job.refresh) {
            const IOReturn ovSt = service->callPlatformFunction(sym, false, &ovFrame, nullptr, nullptr, nullptr);
            if (ovSt == kIOReturnTimeout)
                status = kIOReturnTimeout;
        } else {
            for (;;) {
                if (fenceAbortRequested()) {
                    status = kIOReturnAborted;
                    break;
                }
                const uint64_t waitNow = mach_absolute_time();
                if (hardDeadline != UINT64_MAX && waitNow >= hardDeadline) {
                    status = kIOReturnTimeout;
                    break;
                }
                const uint64_t sliceCap =
                    (sliceAbs && sliceAbs <= UINT64_MAX - waitNow) ? (waitNow + sliceAbs) : UINT64_MAX;
                ovFrame.surfaces[0] = job.contentOverlay;
                ovFrame.surfaces[1] = nullptr;
                ovFrame.deadline = sliceCap < hardDeadline ? sliceCap : hardDeadline;
                const IOReturn ovSt = service->callPlatformFunction(sym, false, &ovFrame, nullptr, nullptr, nullptr);
                if (fenceAbortRequested()) {
                    if (ovSt == kIOReturnTimeout)
                        status = kIOReturnAborted;
                    break;
                }
                if (ovSt != kIOReturnTimeout) {
                    if (ovSt == kIOReturnUnsupported)
                        status = kIOReturnUnsupported;
                    break;
                }
            }
        }
        if (ovFrame.done > frame.done)
            frame.done = ovFrame.done;
    }
    if (status == kIOReturnUnsupported) {
        __atomic_store_n(&fGpuFrameMode, 2u, __ATOMIC_RELEASE);
        return status;
    }
    *handled = true;
    *fence = frame.fence;
    if (frame.done > start) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &waited);
        fGpuFrameWaits++;
        fGpuFrameWaitNs += waited;
        if (waited > fGpuFrameWaitMaxNs)
            fGpuFrameWaitMaxNs = waited;
    }
    if (status == kIOReturnTimeout)
        fGpuFrameUnfinished++;
    return status;
}

// The copy thread, 1 ms before a refresh while the GPU draws job.base: commit the newest cursor
// over fFlippedSurface via PianoDpu keepBase (cursorOnlyReuse) and complete its Layer-1 swaps
// asynchronously (erhai PR #571, default on via piano-dpu-cursor=1; =0 disables).
bool NativeGopDisplay::showCursor(Job &job)
{
    if (!fHwCursorMode || !fPanel.flipped || !fFlippedSurface)
        return false;
    // After a refresh-rate switch, defer async cursorOnlyReuse so runJob() performs a full
    // base + QSEED geometry + UBWC4 + HW cursor re-commit at the new timing.
    if (__atomic_load_n(&fModeSwitchGen, __ATOMIC_ACQUIRE) != fSeenModeSwitchGen)
        return false;
    IOService *service = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    const OSSymbol *sym = __atomic_load_n(&fGpuFrameUseAlias, __ATOMIC_ACQUIRE) ? fGpuFrameAliasSymbol : fGpuFrameSymbol;
    if (!service || !sym)
        return false;
    gopcompose::CursorTaken taken;
    IOLockLock(fCopyLock);
    if (fPanelPower.canPresent())
        taken = gopcompose::takeCursor(fSlot, fBusy, job);
    if (taken.shared && job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->retain();
    IOLockUnlock(fCopyLock);
    releaseJob(taken.dropped);
    if (!taken.show)
        return false;
    GpuFrame drawn = {{job.overlay, nullptr}, mach_absolute_time(), 0, 0, 0, 0};
    if (service->callPlatformFunction(sym, false, &drawn, nullptr, nullptr, nullptr) == kIOReturnTimeout)
        return false;
    const Pointer pointer = pointerOf(job);
    const gopcompose::Overlay &o = pointer.overlay;
    const Rect &onPanel = pointer.onPanel;
    const uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    const bool flipScaled = !gopscale::identity(
        fFlippedGeometry, uint32_t(ioSurfaceWidth(fFlippedSurface)),
        uint32_t(ioSurfaceHeight(fFlippedSurface)), width, height);
    const CursorFlipInfo cursorInfo{&pointer};
    const OverlayFlipInfo overlayInfo{fFlippedOverlay, fFlippedOverlayGeometry};
    PianoDpuFlipRequest request{};
    if (!dpuFlip(fFlippedSurface, &request, true, flipScaled ? &fFlippedGeometry : nullptr, &cursorInfo, true,
                 (fMultiLayerMode && fFlippedOverlay) ? &overlayInfo : nullptr))
        return false;
    fFlips++;
    fCursorJobs++;
    fPanel.cursor = onPanel;
    if (!onPanel.empty()) {
        fCursorX = o.x;
        fCursorY = o.y;
    }
    job.overlayChanged = false;
    uint64_t cursorDoneSerial = 0;
    IOLockLock(fCopyLock);
    cursorDoneSerial = fBusy.cursor;
    fCursorSerial = cursorDoneSerial;
    IOLockUnlock(fCopyLock);
    if (!fExternal && request.latched) {
        const uint64_t hwVsyncAbs = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
        const uint64_t latchAbs = request.latchTimeAbs ? request.latchTimeAbs
                                                       : (hwVsyncAbs ? hwVsyncAbs : mach_absolute_time());
        const uint64_t content = job.newestContent();
        if (content && content != fPresentedContent)
            fPresentedContent = content;
        recordPresented(content, cursorDoneSerial, true, latchAbs);
    }
    if (fJobDone)
        fJobDone->interruptOccurred(nullptr, nullptr, 0);
    return true;
}

// The newest fence the GPU handed out (the swap path only: it also looks PianoA830's service up, once a second until found).
bool NativeGopDisplay::gpuFence(uint32_t *fence, uint32_t *retiredOut)
{
    if (!fGpuFenceSymbol)
        return false;
    IOService *gpu = ensureGpu();
    if (!gpu)
        return false;
    uint32_t retired = 0;
    const bool ok = gpu->callPlatformFunction(fGpuFenceSymbol, false, fence, &retired, nullptr, nullptr) == kIOReturnSuccess;
    if (ok && retiredOut)
        *retiredOut = retired;
    return ok;
}

bool NativeGopDisplay::querySurfaceFences(IOSurface *layer0, IOSurface *layer1, IOSurface *layer2, uint32_t *issued, uint32_t *retired, uint32_t *status)
{
    if (!fSurfaceSync || !fGpuSurfaceFencesSymbol || !issued || !retired)
        return false;
    IOService *gpu = ensureGpu();
    if (!gpu)
        return false;
    static_assert(kMuyuGpuSurfaceMaxKeys >= 3u, "MuyuGpuSurfaceFenceQuery must hold base+cursor+overlay");
    MuyuGpuSurfaceFenceQuery q{};
    const void *unique[3] = {};
    const unsigned n = gopcompose::collectUniqueSurfaces(layer0, layer1, layer2, unique);
    for (unsigned i = 0; i < n; ++i) {
        IOSurface *s = static_cast<IOSurface *>(const_cast<void *>(unique[i]));
        IOMemoryDescriptor *md = ioSurfaceMemory(s);
        if (!md || !lookupOrWireSurfaceKey(s, md, &q.keys[q.count]))
            return false;
        ++q.count;
    }
    if (!q.count)
        return false;
    if (gpu->callPlatformFunction(fGpuSurfaceFencesSymbol, false, &q, nullptr, nullptr, nullptr) != kIOReturnSuccess)
        return false;
    if (status)
        *status = q.status;
    if (!q.ok)
        return false;
    *issued = q.issued;
    *retired = q.retired;
    return true;
}

bool NativeGopDisplay::gpuHoldSnapshot(DisplayHoldSnapshot *out)
{
    if (!out)
        return false;
    *out = DisplayHoldSnapshot{};
    if (!fGpuHoldSymbol)
        return false;
    IOService *gpu = ensureGpu();
    if (!gpu)
        return false;
    return gpu->callPlatformFunction(fGpuHoldSymbol, false, nullptr, out, nullptr, nullptr) == kIOReturnSuccess;
}

uint64_t NativeGopDisplay::gpuHoldWatermark()
{
    if (!fExternal)
        __atomic_add_fetch(&gHoldWmCalls, 1ull, __ATOMIC_RELAXED);
    if (!fGpuHoldSymbol) {
        if (!fExternal) {
            __atomic_add_fetch(&gHoldWmFail, 1ull, __ATOMIC_RELAXED);
            __atomic_store_n(&gHoldWmLastErr, int32_t(kIOReturnNotReady), __ATOMIC_RELAXED);
        }
        return 0;
    }
    IOService *gpu = ensureGpu();
    if (!gpu) {
        if (!fExternal) {
            __atomic_add_fetch(&gHoldWmFail, 1ull, __ATOMIC_RELAXED);
            __atomic_store_n(&gHoldWmLastErr, int32_t(kIOReturnNotFound), __ATOMIC_RELAXED);
        }
        return 0;
    }
    // Request just the watermark. Older providers ignore param3 and fill the full snapshot.
    DisplayHoldSnapshot snap{};
    const auto status = gpu->callPlatformFunction(fGpuHoldSymbol, false, nullptr, &snap, reinterpret_cast<void *>(1), nullptr);
    if (status != kIOReturnSuccess) {
        if (!fExternal) {
            __atomic_add_fetch(&gHoldWmFail, 1ull, __ATOMIC_RELAXED);
            __atomic_store_n(&gHoldWmLastErr, int32_t(status), __ATOMIC_RELAXED);
        }
        return 0;
    }
    if (snap.watermark && !fExternal)
        __atomic_add_fetch(&gHoldWmNonZero, 1ull, __ATOMIC_RELAXED);
    return snap.watermark;
}

IOReturn NativeGopDisplay::waitGpuHold(uint64_t watermark, DisplayHoldWaitResult *out)
{
    if (!out)
        return kIOReturnBadArgument;
    *out = DisplayHoldWaitResult{};
    out->watermark = watermark;
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (!gpu || !fGpuHoldSymbol || !watermark)
        return kIOReturnNotReady;
    const uint64_t start = mach_absolute_time();
    const auto elapsedMs = [start]() -> uint64_t {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
        return ns / 1000000ull;
    };
    IOReturn lastStatus = kIOReturnTimeout;
    const gopfence::HoldWaitOutcome outcome = gopfence::waitHoldChunked(
        fGpuFenceWaitMs,
        [&](uint32_t sliceMs) -> gopfence::HoldWaitOutcome {
            lastStatus = gpu->callPlatformFunction(fGpuHoldSymbol, false, reinterpret_cast<void *>(1),
                                                   reinterpret_cast<void *>(uintptr_t(watermark)),
                                                   reinterpret_cast<void *>(uintptr_t(sliceMs)), out);
            if (lastStatus == kIOReturnSuccess)
                return gopfence::HoldWaitOutcome::Drained;
            if (lastStatus == kIOReturnTimeout || out->timedOut)
                return gopfence::HoldWaitOutcome::TimedOut;
            return gopfence::HoldWaitOutcome::NotReady;
        },
        elapsedMs,
        [this]() { return fenceAbortRequested(); });
    if (outcome == gopfence::HoldWaitOutcome::Aborted) {
        out->timedOut = false;
        return kIOReturnAborted;
    }
    if (outcome == gopfence::HoldWaitOutcome::Drained)
        return kIOReturnSuccess;
    if (outcome == gopfence::HoldWaitOutcome::TimedOut) {
        out->timedOut = true;
        return kIOReturnTimeout;
    }
    return lastStatus;
}

void NativeGopDisplay::armGpuFenceDeadline(uint32_t fence, bool noteActivity)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (fExternal || (!fence && !noteActivity) || !gpu || !fGpuDeadlineSymbol)
        return;
    uint64_t marginAbs = 0;
    nanoseconds_to_absolutetime(500000ULL, &marginAbs);
    const uint64_t periodAbs = effectivePeriodAbs();
    const uint64_t deadlineAbs = goprefresh::fenceDeadlineAbs(
        mach_absolute_time(), __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE), periodAbs, marginAbs);
    gpu->callPlatformFunction(fGpuDeadlineSymbol, false, reinterpret_cast<void *>(uintptr_t(fence)),
                              reinterpret_cast<void *>(uintptr_t(deadlineAbs)),
                              noteActivity ? nullptr : reinterpret_cast<void *>(1), nullptr);
}

// The copy thread: until the GPU retired fence (32-bit sequence numbers), at most fGpuFenceWaitMs (the hang guard). True when the GPU
// retired it; *answered false when the GPU does not answer (no fence to go by: the job is drawn as without fences).
bool NativeGopDisplay::waitGpuFence(uint32_t fence, bool *answered, bool *abortedOut)
{
    *answered = false;
    if (abortedOut)
        *abortedOut = false;
    if (fenceAbortRequested()) {
        if (abortedOut)
            *abortedOut = true;
        return false;
    }
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (!gpu)
        return false;
    const uint64_t start = mach_absolute_time();
    const uint32_t mode = __atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE);
    const bool deadline = mode == gopfence::Deadline;
    FencePollTiming sample;
    const auto elapsed = [start] {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
        return ns;
    };
    DisplayFenceSignal signal;
    uint64_t irqChanges = 0, timerWakes = 0;
    const auto readFence = [&](uint32_t *retired) {
        uint32_t submitted = 0;
        return gpu->callPlatformFunction(fGpuFenceSymbol, false, &submitted, retired,
                                         fGpuFenceIrq ? &signal : nullptr, nullptr) == kIOReturnSuccess;
    };
    const uint32_t pollNs = fGpuFenceIrq ? gopfence::kIrqGuardNs : gopfence::kPollNs;
    const auto sleepPoll = [&](uint32_t delayNs) {
        const uint64_t before = mode == gopfence::Unavailable ? 0 : elapsed();
        // When the GPU IRQ wait channel is attached, let the interrupt wake the thread and keep a 10 ms guard timeout;
        // a missing IRQ or disabled fence IRQ retains the original 500 us low-leeway timer.
        const uint32_t waitNs = signal.sequence ? delayNs : (deadline || delayNs < 500000u ? delayNs : 500000u);
        const event_t channel = signal.sequence ? const_cast<uint32_t *>(signal.sequence)
                                                : reinterpret_cast<event_t>(&fGpuFencePollMode);
        __atomic_store_n(&fActiveFenceWakeChannel, reinterpret_cast<uintptr_t>(channel), __ATOMIC_SEQ_CST);
        if (assert_wait_timeout_with_leeway(channel, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY,
                                            waitNs, 0, 1) == THREAD_WAITING) {
            // Close the race between the provider's pre-read sample / power-off abort and assert_wait.
            // Every wake, including unrelated interrupts or power-off wakeup, returns to the fence test.
            if (signal.changed() || fenceAbortRequested()) {
                clear_wait(current_thread(), THREAD_AWAKENED);
                if (signal.changed())
                    ++irqChanges;
            } else if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) {
                ++timerWakes;
            } else if (signal.changed()) {
                ++irqChanges;
            }
        }
        __atomic_store_n(&fActiveFenceWakeChannel, 0u, __ATOMIC_RELEASE);
        if (mode != gopfence::Unavailable) {
            const uint64_t slept = elapsed() - before;
            sample.sleeps++;
            sample.sleepNs += slept;
            sample.lateSleeps += slept > 2 * (signal.sequence ? pollNs : gopfence::kPollNs);
        }
    };
    const auto result = gopfence::waitWithAbort(
        fence, fGpuFenceWaitMs * 1000000ull, deadline, readFence, elapsed, sleepPoll,
        [this]() { return fenceAbortRequested(); }, pollNs);
    const uint64_t waited = elapsed();
    if (fGpuWaitLog) {
        IOLockLock(fCopyLock);
        auto &t = fGpuTiming;
        ++t.waits;
        t.waitNs += waited;
        if (waited > t.maxNs) t.maxNs = waited;
        t.timeouts += result.timedOut;
        t.irqChanges += irqChanges;
        t.timerWakes += timerWakes;
        if (mode != gopfence::Unavailable) {
            auto &sum = fFencePollTiming[deadline ? 1 : 0];
            sum.waits++;
            sum.sleeps += sample.sleeps;
            sum.sleepNs += sample.sleepNs;
            sum.lateSleeps += sample.lateSleeps;
        }
        IOLockUnlock(fCopyLock);
    }
    *answered = result.answered;
    if (abortedOut)
        *abortedOut = result.aborted;
    return result.retired;
}

// The copy thread, without waiting: whether the GPU retired fence (true when it does not answer).
bool NativeGopDisplay::gpuRetired(uint32_t fence)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    uint32_t submitted = 0, retired = 0;
    if (!gpu || !fGpuFenceSymbol ||
        gpu->callPlatformFunction(fGpuFenceSymbol, false, &submitted, &retired, nullptr, nullptr) != kIOReturnSuccess)
        return true;
    return static_cast<int32_t>(retired - fence) >= 0;
}

void NativeGopDisplay::copyThreadMain(void *owner, wait_result_t)
{
    thread_set_thread_name(current_thread(), "native-gop-copy");
    thread_precedence_policy_data_t prio = {11};   // elevate above BASEPRI_KERNEL (81 -> 92, BASEPRI_PREEMPT)
    (void)thread_policy_set(current_thread(), THREAD_PRECEDENCE_POLICY,
                            reinterpret_cast<thread_policy_t>(&prio), THREAD_PRECEDENCE_POLICY_COUNT);
    static_cast<NativeGopDisplay *>(owner)->copyLoop();
    thread_terminate(current_thread());
}

void NativeGopDisplay::fenceThreadMain(void *owner, wait_result_t)
{
    thread_set_thread_name(current_thread(), "native-gop-fence");
    thread_precedence_policy_data_t prio = {11};   // match native-gop-copy preemption priority
    (void)thread_policy_set(current_thread(), THREAD_PRECEDENCE_POLICY,
                            reinterpret_cast<thread_policy_t>(&prio), THREAD_PRECEDENCE_POLICY_COUNT);
    static_cast<NativeGopDisplay *>(owner)->fenceLoop();
    thread_terminate(current_thread());
}

// Stage 1 GPU synchronization for a job: resolves GpuFrame (TurnipMetal) or DisplayHold + per-surface
// fence + ring fence (NativeAdrenoMetalV2). Never touches DPU/MMIO/panel/surfaceMaps state so it can
// run concurrently on fenceLoop while copyLoop latches the previous frame on VSync.
void NativeGopDisplay::resolveJobFences(Job &job, bool *answeredOut, bool *retiredOut, bool *coveredOut,
                                        uint32_t *tracedFenceOut, bool *tracedFencedOut, bool onFenceThread,
                                        bool *powerAbortedOut)
{
    bool answered = false;   // a GPU that does not answer has no fence to go by: drawn as without fences
    bool retired = true;
    bool covered = false;
    bool powerAborted = fenceAbortRequested();
    uint32_t tracedFence = job.fence;
    bool tracedFenced = job.fenced;
    if (powerAborted) {
        *answeredOut = false;
        *retiredOut = false;
        *coveredOut = false;
        *tracedFenceOut = tracedFence;
        *tracedFencedOut = tracedFenced;
        if (powerAbortedOut)
            *powerAbortedOut = true;
        return;
    }
    bool gpuFrameHandled = false;
    const IOReturn gpuFrameStatus = waitGpuFrame(job, &tracedFence, &gpuFrameHandled, onFenceThread);
    if (gpuFrameStatus == kIOReturnAborted || fenceAbortRequested()) {
        powerAborted = true;
        retired = false;
        covered = false;
    } else if (gpuFrameHandled) {
        const gopcompose::GpuFrameOutcome outcome = gopcompose::classifyGpuFrameStatus(int32_t(gpuFrameStatus));
        retired = outcome.retired;
        covered = outcome.covered;
        answered = outcome.answered;
        tracedFenced = !retired || tracedFence != 0;
    } else {
        gopcompose::HoldFenceCover holdCover{};
        bool surfaceSyncResolved = false;
        if (job.holdWatermark) {
            DisplayHoldWaitResult holdRes{};
            const uint64_t holdStart = fGpuWaitLog ? mach_absolute_time() : 0;
            const IOReturn holdStatus = waitGpuHold(job.holdWatermark, &holdRes);
            if (fGpuWaitLog) {
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - holdStart, &ns);
                IOLockLock(fCopyLock);
                ++fGpuTiming.holds;
                fGpuTiming.holdNs += ns;
                IOLockUnlock(fCopyLock);
            }
            if (holdStatus == kIOReturnAborted || fenceAbortRequested()) {
                powerAborted = true;
                retired = false;
                covered = false;
            } else if (holdStatus == kIOReturnSuccess) {
                if (fSurfaceSync && (job.base || job.overlay || job.contentOverlay)) {
                    IOSurface *s0 = static_cast<IOSurface *>(const_cast<void *>(job.base));
                    IOSurface *s1 = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
                    IOSurface *s2 = static_cast<IOSurface *>(const_cast<void *>(job.contentOverlay));
                    uint32_t surfIssued = 0, surfRetired = 0, surfStatus = 0;
                    if (querySurfaceFences(s0, s1, s2, &surfIssued, &surfRetired, &surfStatus)) {
                        surfaceSyncResolved = true;
                        if (static_cast<int32_t>(surfRetired - surfIssued) >= 0) {
                            answered = true;
                            retired = true;
                            covered = true;
                            tracedFenced = true;
                            tracedFence = surfIssued;
                            if (fPacing)
                                __atomic_fetch_add(&fPacing->surfaceSyncHoldElided, 1ull, __ATOMIC_RELAXED);
                        } else {
                            tracedFenced = true;
                            tracedFence = surfIssued;
                            if (job.kind != Job::kNone && !gpuRetired(surfIssued))
                                armGpuFenceDeadline(surfIssued, false);
                            bool fenceAnswered = false, fenceAborted = false;
                            const bool fenceRetired = waitGpuFence(surfIssued, &fenceAnswered, &fenceAborted);
                            if (fenceAborted || fenceAbortRequested()) {
                                powerAborted = true;
                                retired = false;
                                covered = false;
                            } else if (!fenceAnswered) {
                                answered = false;
                                retired = true;
                                covered = false;
                            } else {
                                answered = true;
                                retired = fenceRetired;
                                covered = retired;
                            }
                            if (fPacing)
                                __atomic_fetch_add(&fPacing->surfaceSyncHoldNarrowed, 1ull, __ATOMIC_RELAXED);
                        }
                    } else if (fPacing) {
                        __atomic_fetch_add(&fPacing->surfaceSyncFallback, 1ull, __ATOMIC_RELAXED);
                    }
                }
                if (!powerAborted && !surfaceSyncResolved && holdRes.fenceCount) {
                    tracedFenced = true;
                    for (uint32_t fi = 0; fi < holdRes.fenceCount; ++fi) {
                        if (fenceAbortRequested()) {
                            powerAborted = true;
                            retired = false;
                            covered = false;
                            break;
                        }
                        const uint32_t ringFence = static_cast<uint32_t>(holdRes.fences[fi].seqno);
                        if (!ringFence)
                            continue;
                        tracedFence = ringFence;
                        if (job.kind != Job::kNone && !gpuRetired(ringFence))
                            armGpuFenceDeadline(ringFence, false);
                        bool fenceAnswered = false, fenceAborted = false;
                        const bool fenceRetired = waitGpuFence(ringFence, &fenceAnswered, &fenceAborted);
                        if (fenceAborted || fenceAbortRequested()) {
                            powerAborted = true;
                            retired = false;
                            covered = false;
                            break;
                        }
                        if (!fenceAnswered) {
                            answered = false;
                            retired = true;
                            covered = false;
                            break;
                        }
                        answered = true;
                        if (!fenceRetired)
                            retired = false;
                        holdCover.noteWaited(holdRes.fences[fi].ring, ringFence);
                    }
                    if (!powerAborted && answered && retired)
                        covered = true;
                }
            } else if (holdStatus == kIOReturnTimeout || holdRes.timedOut) {
                answered = true;
                retired = false;
                covered = false;
            }
        }
        if (!powerAborted && !surfaceSyncResolved && holdCover.needsFence(job, retired)) {
            tracedFenced = true;
            tracedFence = job.fence;
            if (job.holdWatermark && job.kind != Job::kNone && !gpuRetired(job.fence))
                armGpuFenceDeadline(job.fence, false);
            bool fenceAnswered = false, fenceAborted = false;
            const bool fenceRetired = waitGpuFence(job.fence, &fenceAnswered, &fenceAborted);
            if (fenceAborted || fenceAbortRequested()) {
                powerAborted = true;
                retired = false;
                covered = false;
            } else if (!fenceAnswered) {
                answered = false;
                retired = true;
                covered = false;
            } else {
                answered = true;
                if (!fenceRetired)
                    retired = false;
                covered = retired;
            }
        }
    }
    gopcompose::HoldFenceCover::syncJobFence(job, tracedFenced, tracedFence);
    erhaiTrace(fTrace, kErhaiTraceFenceDone, uint32_t(job.content), tracedFence,
               (retired ? 1u : 0u) | (answered ? 2u : 0u) | (tracedFenced ? 4u : 0u) | (job.refresh ? 8u : 0u));
    *answeredOut = answered;
    *retiredOut = retired;
    *coveredOut = covered;
    *tracedFenceOut = tracedFence;
    *tracedFencedOut = tracedFenced;
    if (powerAbortedOut)
        *powerAbortedOut = powerAborted;
}

// Stage 1 thread (native-gop-fence): pops waiting jobs from fSlot while Stage 2 (copyLoop) is latching
// the previous frame on DPU VSync, resolves GPU hold/surface/ring fences in parallel, and hands the
// ready job into fReadySlot for zero-stall DPU flip/latch presentation.
void NativeGopDisplay::fenceLoop()
{
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        if (!fPanelPower.canPresent()) {
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        if (fReadySlot.busy) {
            IOLockSleep(fCopyLock, &fReadySlot, THREAD_UNINT);
            continue;
        }
        if (fSlot.busy && fSlot.job.kind == Job::kCursor &&
            !fSlot.job.refresh && !fSlot.job.ordered && fHwCursorMode &&
            __atomic_load_n(&fLastFlipped, __ATOMIC_ACQUIRE)) {
            const uint64_t period = effectivePeriodAbs();
            const uint64_t vsync = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
            if (period && vsync) {
                uint64_t leadAbs = 0;
                nanoseconds_to_absolutetime(2500000ULL, &leadAbs);
                const uint64_t wakeAt = goprefresh::cursorCoalesceWakeAbs(mach_absolute_time(), vsync, period, leadAbs);
                if (wakeAt) {
                    IOLockSleepDeadline(fCopyLock, &fSlot, wakeAt, THREAD_UNINT);
                    continue;
                }
            }
        }
        Job job;
        if (!gopcompose::takeFenceJob(fSlot, fReadySlot, fFenceBusy, &job)) {
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        uint64_t waited = 0;
        const uint64_t wakeNow = mach_absolute_time();
        if (wakeNow > fCopyRequestTime)
            absolutetime_to_nanoseconds(wakeNow - fCopyRequestTime, &waited);
        IOLockUnlock(fCopyLock);
        ERHAI_TRACE(fTrace, kErhaiTraceCopyWake, uint32_t(job.content),
                    waited / 1000ull > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(waited / 1000ull),
                    static_cast<uint32_t>(job.kind) | (job.refresh ? 1u << 8 : 0u) |
                        (job.fenced ? 1u << 16 : 0u) | (job.holdWatermark ? 1u << 17 : 0u));
        if (waited > 20000000) {
            fWakeLate++;
            if (waited > fWakeMaxNs)
                fWakeMaxNs = waited;
        }
        bool answered = false, retired = true, covered = false, tracedFenced = job.fenced, powerAborted = false;
        uint32_t tracedFence = job.fence;
        resolveJobFences(job, &answered, &retired, &covered, &tracedFence, &tracedFenced, /*onFenceThread=*/true,
                         &powerAborted);
        IOLockLock(fCopyLock);
        if (fCopyStop) {
            fFenceBusy = gopcompose::Busy();
            IOLockWakeup(fCopyLock, &fReadySlot, true);
            IOLockUnlock(fCopyLock);
            releaseJob(job);
            IOLockLock(fCopyLock);
            break;
        }
        while (fReadySlot.busy && !fCopyStop)
            IOLockSleep(fCopyLock, &fReadySlot, THREAD_UNINT);
        if (fCopyStop) {
            fFenceBusy = gopcompose::Busy();
            IOLockWakeup(fCopyLock, &fReadySlot, true);
            IOLockUnlock(fCopyLock);
            releaseJob(job);
            IOLockLock(fCopyLock);
            break;
        }
        gopcompose::ReadyJob ready{};
        ready.job = job;
        ready.answered = answered;
        ready.retired = retired;
        ready.covered = covered;
        ready.tracedFence = tracedFence;
        ready.tracedFenced = tracedFenced;
        ready.abortedForPower = powerAborted || !fPanelPower.wantedOn;
        (void)gopcompose::publishReadyJob(fFenceBusy, fReadySlot, ready);
        IOLockWakeup(fCopyLock, &fReadySlot, true);
    }
    fFenceThreadDone = true;
    IOLockWakeup(fCopyLock, &fFenceThreadDone, false);
    IOLockWakeup(fCopyLock, &fReadySlot, true);
    IOLockUnlock(fCopyLock);
}

// The copy thread (Stage 2 in 2-stage pipeline mode, or single-stage when native-gop-display-pipeline=0):
// SOLE owner of DPU flips, boot framebuffer composition, surface maps, panel power, and boot-back retries.
void NativeGopDisplay::copyLoop()
{
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        auto &retry = fPacing->panelRetry;
        static constexpr uint64_t kPanelWakeRetryDelayNs = 200000000ull;  // 200 ms bounded retry
        const bool twoStage = fPipeline2Stage;
        if (fPanelPower.pending && twoStage && !gopcompose::pipelineQuiescedForPower(fFenceBusy, fReadySlot)) {
            // Drain any already-fence-retired job in fReadySlot before sleeping so fDoneSerial advances cleanly;
            // if Stage 1 is still finishing an in-flight GPU wait, wait until it completes and clears fFenceBusy.
            if (!fReadySlot.busy) {
                IOLockSleep(fCopyLock, &fReadySlot, THREAD_UNINT);
                continue;
            }
        }
        bool on;
        if ((!twoStage || gopcompose::pipelineQuiescedForPower(fFenceBusy, fReadySlot)) && fPanelPower.begin(on)) {
            const uint32_t system = fPanelSystem, api = fPanelAPI;
            IOLockUnlock(fCopyLock);
            const bool awakeConfirmed = setPanelPower(on, system, api);
            const bool needsWake = fPanelNeedsWake;
            IOLockLock(fCopyLock);
            if (gopcompose::shouldFinishPanelWake(on, awakeConfirmed, needsWake)) {
                fPanelPower.finish(on);
                retry = {};
                if (on && fPanelPower.wakeComplete && fBacklightCallout && fPacing) {
                    uint64_t timeoutAbs = 0;
                    nanoseconds_to_absolutetime(gopcompose::WakeBacklightGate::kDefaultTimeoutNs, &timeoutAbs);
                    fPacing->wakeBacklightGate.arm(mach_absolute_time(), timeoutAbs);
                } else if (!on && fPacing) {
                    fPacing->wakeBacklightGate.cancel();
                }
            } else if (fPanelPower.wantedOn && !fPanelPower.pending) {
                uint64_t delayAbs = 0;
                nanoseconds_to_absolutetime(kPanelWakeRetryDelayNs, &delayAbs);
                if (!retry.schedule(mach_absolute_time(), delayAbs))
                    GOPLOG("panel wake exhausted %u retries; keeping backlight off\n", retry.attempts);
            } else {
                retry = {};
            }
            if (fPanelPower.wakeComplete) {
                if (fBootBackRetry.active)
                    fBootBackRetryDue = true;
                if (twoStage)
                    IOLockWakeup(fCopyLock, &fSlot, true);
                IOLockUnlock(fCopyLock);
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
                IOLockLock(fCopyLock);
            }
            continue;
        }
        if (retry.due && fPanelPower.wantedOn && !fPanelPower.pending && !fPanelPower.ready) {
            const uint64_t nowAbs = mach_absolute_time();
            if (nowAbs >= retry.due) {
                retry.due = 0;
                if (fPanelPower.requeueWake())
                    continue;
            } else {
                IOLockSleepDeadline(fCopyLock, twoStage ? static_cast<void *>(&fReadySlot) : static_cast<void *>(&fSlot),
                                    retry.due, THREAD_UNINT);
                continue;
            }
        }
        if (fBootBackRetry.active && fBootBackRetryDue && fPanelPower.canPresent()) {
            fBootBackRetryDue = false;
            const uint32_t attemptNo = fBootBackRetry.attempts + 1;
            IOLockUnlock(fCopyLock);
            PianoDpuFlipRequest bootReq{};
            const bool bootOk = dpuFlip(nullptr, &bootReq);
            if (bootOk) {
                setFlippedSurface(nullptr, {});
                fPanel.flipped = false;
                fPanel.current = false;
                fPanel.cursor = Rect();
            }
            IOLockLock(fCopyLock);
            uint64_t releaseSerial = 0;
            bool exhausted = false;
            const bool release = fBootBackRetry.onAttempt(bootOk, &releaseSerial, &exhausted);
            __atomic_store_n(&fBootBackRetryActive, fBootBackRetry.active ? 1u : 0u, __ATOMIC_RELEASE);
            bool signalRetry = false;
            if (release) {
                if (bootOk) {
                    fLastBaseFlipLatchedSerial = 0;
                    if (releaseSerial > fLastBootBackSerial)
                        fLastBootBackSerial = releaseSerial;
                }
                if (releaseSerial > fDoneSerial)
                    fDoneSerial = releaseSerial;
                signalRetry = fWaitSerial && fDoneSerial >= fWaitSerial;
            }
            IOLockUnlock(fCopyLock);
            if (bootOk) {
                GOPLOG("flip mode: boot-back retry succeeded on attempt %u; releasing held swap slot\n", attemptNo);
            } else if (exhausted) {
                GOPLOG("flip mode: boot-back retry exhausted after %u attempts (%s); releasing held swap slot to prevent deadlock\n",
                       attemptNo, pianoDpuFlipResultName(bootReq.result));
            } else if (attemptNo <= 4) {
                GOPLOG("flip mode: boot-back retry %u/%u failed (%s); keeping swap slot pinned\n",
                       attemptNo, gopcompose::BootBackRetry::kDefaultMaxAttempts, pianoDpuFlipResultName(bootReq.result));
            }
            if (signalRetry && fJobDone)
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
            IOLockLock(fCopyLock);
            continue;
        }
        Job job;
        bool answered = false;
        bool retired = true;
        bool covered = false;
        uint32_t tracedFence = 0;
        bool tracedFenced = false;
        bool abortedForPower = false;
        uint64_t waited = 0;
        bool ranStandaloneFallback = false;
        if (twoStage && fPendingCursorOvertake) {
            fPendingCursorOvertake = false;
            Job curJob;
            if (fPanelPower.canPresent() &&
                gopcompose::takeStandaloneCursor2(fSlot, fFenceBusy, fReadySlot, fBusy, &curJob)) {
                IOLockUnlock(fCopyLock);
                const bool shown = showCursor(curJob);
                IOLockLock(fCopyLock);
                const gopcompose::StandaloneCursorOutcome co =
                    gopcompose::finishStandaloneCursor2(fBusy, shown, fDoneSerial, fWaitSerial);
                if (!co.fallbackToRunJob) {
                    fDoneSerial = co.doneSerial;
                    IOLockUnlock(fCopyLock);
                    releaseJob(curJob);
                    if (co.signal && fJobDone)
                        fJobDone->interruptOccurred(nullptr, nullptr, 0);
                    IOLockLock(fCopyLock);
                    continue;
                }
                // showCursor() returned early (not flipped, mode-switch, !taken.show, GpuFrame timeout,
                // or dpuFlip failed): keep curJob in fBusy and fall through to resolveJobFences()+runJob()+finishJob()
                // so serial N+1 is completed cleanly and fInFlight can never deadlock.
                job = curJob;
                ranStandaloneFallback = true;
            }
        }
        if (ranStandaloneFallback) {
            // job is already populated and tracked in fBusy.
        } else if (twoStage) {
            gopcompose::ReadyJob ready{};
            const bool allowDrain = fPanelPower.canPresent() || (fPanelPower.pending && fReadySlot.busy);
            if (!allowDrain || !gopcompose::takeReadyJob(fReadySlot, fBusy, &ready)) {
                if (fPanelPower.canPresent() && fPacing && fPacing->wakeBacklightGate.armed) {
                    if (fPacing->wakeBacklightGate.pollTimeout(mach_absolute_time())) {
                        IOLockUnlock(fCopyLock);
                        if (fJobDone)
                            fJobDone->interruptOccurred(nullptr, nullptr, 0);
                        IOLockLock(fCopyLock);
                        continue;
                    }
                    IOLockSleepDeadline(fCopyLock, &fReadySlot, fPacing->wakeBacklightGate.deadlineAbs, THREAD_UNINT);
                    continue;
                }
                IOLockSleep(fCopyLock, &fReadySlot, THREAD_UNINT);
                continue;
            }
            // Immediately wake fenceLoop so Frame N+1 starts its GPU fence wait in parallel with Frame N's DPU latch!
            IOLockWakeup(fCopyLock, &fReadySlot, true);
            job = ready.job;
            answered = ready.answered;
            retired = ready.retired;
            covered = ready.covered;
            tracedFence = ready.tracedFence;
            tracedFenced = ready.tracedFenced;
            abortedForPower = ready.abortedForPower || !fPanelPower.wantedOn;
        } else {
            if (fPanelPower.canPresent() && fSlot.busy && fSlot.job.kind == Job::kCursor &&
                !fSlot.job.refresh && !fSlot.job.ordered && fHwCursorMode && fPanel.flipped) {
                // Brief coalesce window before VSync so a standalone kCursor arriving early in a frame
                // does not occupy waitLatch() and push a same-frame window drag (kFull) to VSync N+2.
                const uint64_t period = effectivePeriodAbs();
                const uint64_t vsync = __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE);
                if (period && vsync) {
                    uint64_t leadAbs = 0;
                    nanoseconds_to_absolutetime(2500000ULL, &leadAbs);
                    const uint64_t wakeAt = goprefresh::cursorCoalesceWakeAbs(mach_absolute_time(), vsync, period, leadAbs);
                    if (wakeAt) {
                        IOLockSleepDeadline(fCopyLock, &fSlot, wakeAt, THREAD_UNINT);
                        continue;
                    }
                }
            }
            if (!fPanelPower.canPresent() || !gopcompose::takeJob(fSlot, fBusy, &job)) {
                if (fPanelPower.canPresent() && fPacing && fPacing->wakeBacklightGate.armed) {
                    if (fPacing->wakeBacklightGate.pollTimeout(mach_absolute_time())) {
                        IOLockUnlock(fCopyLock);
                        if (fJobDone)
                            fJobDone->interruptOccurred(nullptr, nullptr, 0);
                        IOLockLock(fCopyLock);
                        continue;
                    }
                    IOLockSleepDeadline(fCopyLock, &fSlot, fPacing->wakeBacklightGate.deadlineAbs, THREAD_UNINT);
                    continue;
                }
                IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
                continue;
            }
            const uint64_t wakeNow = mach_absolute_time();
            if (wakeNow > fCopyRequestTime)
                absolutetime_to_nanoseconds(wakeNow - fCopyRequestTime, &waited);
        }
        const bool rebuildRgb10 = fRgb10Dirty;
        const bool rgb10Hdr = fHdrColorActive;
        if (rebuildRgb10)
            fRgb10Dirty = false;
        IOLockUnlock(fCopyLock);
        if (rebuildRgb10 && fTables) {
            for (uint32_t value = 0; value < 1024u; ++value)
                fTables->rgb10[value] = rgb10Hdr
                    ? gopcompose::pq10ToByte(value)
                    : static_cast<uint8_t>((value * 255u + 511u) / 1023u);
        }
        if (!twoStage) {
            ERHAI_TRACE(fTrace, kErhaiTraceCopyWake, uint32_t(job.content),
                        waited / 1000ull > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(waited / 1000ull),
                        static_cast<uint32_t>(job.kind) | (job.refresh ? 1u << 8 : 0u) |
                            (job.fenced ? 1u << 16 : 0u) | (job.holdWatermark ? 1u << 17 : 0u));
            if (waited > 20000000) {
                fWakeLate++;
                if (waited > fWakeMaxNs)
                    fWakeMaxNs = waited;
            }
        }
        if (fCopyAB) {   // native-gop-display-copy-ab: the read mode the work loop asked for, from this job on
            const uint32_t wanted = __atomic_load_n(&fCopyModeWanted, __ATOMIC_ACQUIRE);
            if (wanted != fCopyMode) {
                releaseSurfaceMaps();
                fCopyMode = wanted;
                fAbSwitches++;
            }
        }
        if (!twoStage || ranStandaloneFallback)
            resolveJobFences(job, &answered, &retired, &covered, &tracedFence, &tracedFenced, /*onFenceThread=*/false,
                             &abortedForPower);
        (void)answered;
        (void)tracedFence;
        (void)tracedFenced;
        bool flipped = false;
        bool holdSlot = false;
        bool jobLatched = false;
        bool jobFullCopied = false;
        bool jobBaseFlipLatched = false;
        bool jobBootBacked = false;
        if (!abortedForPower) {
            if (fShotEnabled)
                __atomic_add_fetch(&fShotEpoch, 1, __ATOMIC_ACQ_REL);
            runJob(job, retired, covered, &flipped, &holdSlot, &jobLatched, &jobFullCopied,
                   &jobBaseFlipLatched, &jobBootBacked);
            if (fShotEnabled)
                __atomic_add_fetch(&fShotEpoch, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&fLastFlipped, flipped, __ATOMIC_RELEASE);
        } else {
            fPanel.current = false;
        }
        IOLockLock(fCopyLock);
        if (jobBaseFlipLatched && job.baseSerial)
            fLastBaseFlipLatchedSerial = job.baseSerial;
        if (jobBootBacked) {
            fLastBaseFlipLatchedSerial = 0;
            if (job.serial > fLastBootBackSerial)
                fLastBootBackSerial = job.serial;
        }
        uint64_t done = 0;
        const bool signal = gopcompose::finishJob(fBusy, &done, fWaitSerial, holdSlot);
        if (holdSlot) {
            const uint64_t retryId = job.serial;
            fBootBackRetry.arm(retryId ? retryId : fWaitSerial);
            __atomic_store_n(&fBootBackRetryActive, 1u, __ATOMIC_RELEASE);
            fBootBackRetryDue = false;
        } else {
            fDoneSerial = done;
            fBootBackRetry.clear();
            __atomic_store_n(&fBootBackRetryActive, 0u, __ATOMIC_RELEASE);
            fBootBackRetryDue = false;
        }
        bool gateSignal = false;
        if (fPacing) {
            if (jobLatched || jobFullCopied)
                gateSignal = fPacing->wakeBacklightGate.onFrameReady(jobLatched, jobFullCopied);
            else if (fPacing->wakeBacklightGate.armed)
                gateSignal = fPacing->wakeBacklightGate.pollTimeout(mach_absolute_time());
        }
        IOLockUnlock(fCopyLock);
        releaseJob(job);
        if ((signal || gateSignal) && fJobDone)
            fJobDone->interruptOccurred(nullptr, nullptr, 0);
        IOLockLock(fCopyLock);
    }
    IOLockUnlock(fCopyLock);
    if (fPanelNeedsWake || fPanelTouch)
        setPanelPower(true, 0, 0);
    OSSafeReleaseNULL(fPanelTouch);
    IOLockLock(fCopyLock);
    fCopyThreadDone = true;
    IOLockWakeup(fCopyLock, &fCopyThreadDone, false);
    IOLockUnlock(fCopyLock);
}

// Any mapping not explicitly marked uncached / write-combine may be CPU-cacheable (including kIOMapDefaultCache on
// normal IOSurfaces). Since GPU-written IOSurfaces are mapped non-coherent into the SMMU on muyu, DC CIVAC must run
// before every read unless the mapping is explicitly non-cacheable.
static_assert(gopcompose::kMapCacheMask == kIOMapCacheMask, "kMapCacheMask drift");
static_assert(gopcompose::kMapDefaultCache == kIOMapDefaultCache, "kMapDefaultCache drift");
static_assert(gopcompose::kMapInhibitCache == kIOMapInhibitCache, "kMapInhibitCache drift");
static_assert(gopcompose::kMapWriteThruCache == kIOMapWriteThruCache, "kMapWriteThruCache drift");
static_assert(gopcompose::kMapCopybackCache == kIOMapCopybackCache, "kMapCopybackCache drift");
static_assert(gopcompose::kMapWriteCombineCache == kIOMapWriteCombineCache, "kMapWriteCombineCache drift");
static_assert(gopcompose::kMapCopybackInnerCache == kIOMapCopybackInnerCache, "kMapCopybackInnerCache drift");

static inline bool mappingMayBeCached(IOMemoryMap *map)
{
    return map && gopcompose::mapOptionsMayBeCached(map->getMapOptions());
}

// The kernel address of a surface's memory, mapped once for the next jobs. *cached: the mapping may be CPU-cacheable.
const uint8_t *NativeGopDisplay::surfaceBytes(IOSurface *surface, IOMemoryDescriptor *memory, bool *cached)
{
    SurfaceMap *slot = &fSurfaceMaps[0];
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (entry.surface == surface && entry.map->getMemoryDescriptor() == memory) {
            entry.used = ++fSurfaceMapClock;
            *cached = mappingMayBeCached(entry.map);
            return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
        }
        if (entry.used < slot->used)
            slot = &entry;
    }
    if (slot->surface)
        dropSurfaceMap(*slot);
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): another holder
    // that prepared it read-only first (PianoDpu's window before 2026-11-15) makes XNU refuse a prepare that may write.
    const PianoPrepared how = pianoPrepareSurface(
        [memory](bool readOnly) { return memory->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
        fMapFailures++;
        return nullptr;
    }
    if (how == pianoPrepareReadOnly && fReadOnlyPrepares++ < 4)
        GOPLOG("a %llux%llu surface's memory is prepared read-only by another holder: read through a read-only prepare (%llu so far)\n",
              ioSurfaceWidth(surface), ioSurfaceHeight(surface), fReadOnlyPrepares);
    const uint32_t surfaceCacheMode = surface ? ioSurfaceCacheMode(surface) : gopcompose::kMapDefaultCache;
    const gopcompose::SurfaceMapOptions mapOpts =
        gopcompose::chooseSurfaceMapOptions((fCopyMode & kCopyCachedRead) != 0, surfaceCacheMode);
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | mapOpts.primaryCache);
    if (!map && mapOpts.primaryCache == kIOMapCopybackCache && !fCachedMapRefused) {
        fCachedMapRefused = true;
        GOPLOG("a cacheable mapping of a %llux%llu surface was refused: it is read uncached\n", ioSurfaceWidth(surface),
              ioSurfaceHeight(surface));
    }
    if (!map && mapOpts.allowDefaultFallback)
        map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    if (!map) {
        memory->complete();
        fMapFailures++;
        return nullptr;
    }
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, map, ++fSurfaceMapClock};
    *cached = mappingMayBeCached(map);
    return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

// Copy mode bit 1: before a cacheable read of memory others write (the GPU through the SMMU, not snooping the CPU's caches), every
// cache line of the range is cleaned and invalidated to the point of coherency by VA (DC CIVAC: a read-permission operation, so a
// read-only mapping takes it; this kernel is not built IO-coherent, so IOKit's incoherent-IO flush would be a set/way flush of the
// whole cache above its bulk size). Lines this alias never dirtied are only dropped; the next loads fetch what memory holds. It runs
// after the job's fence wait, over exactly the rows (or row spans) the job reads; one barrier after the last range.
static void invalidateForRead(const uint8_t *start, uint64_t length, bool barrier = true)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ull << ((ctr >> 16) & 15);   // DminLine: the smallest data cache line
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t p = reinterpret_cast<uintptr_t>(start) & ~(line - 1); p < end; p += line)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    if (barrier)
        __asm__ volatile("dsb sy" ::: "memory");
}

struct GopShotRead {
    NativeGopDisplay *display;
    struct sysctl_req *req;
    GopShotHeader header;
    size_t *pixelBytes;
};

// The frame may be an application's own drawable: CAMetalLayer draws into one again once its use count is 0.
struct SurfaceInUse {
    IOSurface *const surface;
    explicit SurfaceInUse(IOSurface *s) : surface(s && !ioSurfaceProhibitsUseCount(s) ? s : nullptr)
    {
        if (surface)
            ioSurfaceIncrementUseCount(surface);
    }
    ~SurfaceInUse()
    {
        if (surface)
            ioSurfaceDecrementUseCount(surface);
    }
    SurfaceInUse(const SurfaceInUse &) = delete;
};

int NativeGopDisplay::shotRead(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride,
                               uint32_t width, uint32_t height)
{
    auto *read = static_cast<GopShotRead *>(context);
    const SurfaceInUse inUse(reinterpret_cast<IOSurface *>(const_cast<OSObject *>(surface)));
    uint32_t format = GOP_SHOT_BGRA8;
    if (surface) {
        format = ioSurfacePixelFormat(reinterpret_cast<const IOSurface *>(surface));
        if (format != GOP_SHOT_BGRA8 && format != GOP_SHOT_BGA)
            return ENOTSUP;
        if (format == GOP_SHOT_BGA &&
            ioSurfacePlaneCount(reinterpret_cast<IOSurface *>(const_cast<OSObject *>(surface))) > 1)
            return ENOTSUP;
    } else {
        const auto *display = read->display;
        if (display->fVideo.v_width != GOP_SHOT_WIDTH || display->fVideo.v_height != GOP_SHOT_HEIGHT ||
            display->fVideo.v_rowBytes > UINT16_MAX)
            return ENXIO;
        map = display->fScanoutMap;   // stop() drains the OID before releasing this mapping
        stride = static_cast<uint32_t>(display->fVideo.v_rowBytes);
        width = GOP_SHOT_WIDTH;
        height = GOP_SHOT_HEIGHT;
    }
    const uint64_t address = map ? map->getVirtualAddress() : 0;
    const int bounds = gop_shot_bounds_sized(address != 0, map ? map->getLength() : 0, offset, stride, width, height);
    if (bounds)
        return bounds;
    size_t totalBytes = 0;
    if (gop_shot_frame_bytes(width, height, &totalBytes))
        return EINVAL;
    if (!read->req->oldptr)
        return SYSCTL_OUT(read->req, nullptr, totalBytes);
    if (read->req->oldlen < read->req->oldidx || read->req->oldlen - read->req->oldidx < totalBytes)
        return ENOMEM;
    const auto *bytes = reinterpret_cast<const uint8_t *>(address) + offset;
    const bool cached = surface && mappingMayBeCached(map);
    read->header = GopShotHeader{GOP_SHOT_VERSION, width, height, format,
                                 surface ? GOP_SHOT_FLIP : GOP_SHOT_BOOT, 0};
    int error = SYSCTL_OUT(read->req, &read->header, sizeof read->header);
    size_t position = 0, count = 0;
    while (!error) {
        uint64_t at = 0;
        count = gop_shot_chunk_sized(position, stride, width, height, &at);
        if (!count)
            break;
        if (cached)
            invalidateForRead(bytes + at, count);
        error = SYSCTL_OUT(read->req, bytes + at, count);
        position += count;
    }
    if (read->pixelBytes)
        *read->pixelBytes = error ? position - count : position;   // completed pixel chunks
    return error;
}

// While held no swap completes, so WindowServer does not draw again into the frame being read (GopCompose.h, InFlight::readers).
void NativeGopDisplay::holdFrame(bool hold)
{
    if (!fJobDone || !fCopyLock || !fInFlight)
        return;
    IOLockLock(fCopyLock);
    fInFlight->readers += hold ? 1u : -1u;
    IOLockUnlock(fCopyLock);
    if (!hold)
        fJobDone->interruptOccurred(nullptr, nullptr, 0);
}

int NativeGopDisplay::shotSysctl(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
    auto *display = static_cast<NativeGopDisplay *>(arg);
    const int access = gop_shot_access(display->fShotEnabled, kauth_cred_issuser(kauth_cred_get()), req->newptr != 0);
    if (access)
        return access;
    const size_t headerIdx = req->oldidx;
    const auto nowUs = [] {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
    };
    const bool diagnose = display->fShotDiagnostics && req->oldptr != 0;
    const uint64_t startUs = diagnose ? nowUs() : 0;
    const uint64_t epoch = __atomic_load_n(&display->fShotEpoch, __ATOMIC_ACQUIRE);
    PianoDpuScanoutDiagnostics dpuDiagnostics;
    size_t pixelBytes = 0;
    GopShotRead read{display, req, {}, diagnose ? &pixelBytes : nullptr};
    PianoDpuScanoutRequest request{shotRead, &read, 0, false};
    OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    display->holdFrame(true);
    const IOReturn result = dpu ? dpu->callPlatformFunction(kPianoDpuScanoutFunction, false, &request,
                                                          diagnose ? &dpuDiagnostics : nullptr, nullptr, nullptr)
                                : kIOReturnNotFound;
    display->holdFrame(false);
    OSSafeReleaseNULL(dpu);
    if (result == kIOReturnNotFound)
        request.error = shotRead(&read, nullptr, nullptr, 0, 0, 0, 0);
    else if (result != kIOReturnSuccess)
        return ENXIO;
    if (request.error)
        return request.error;
    if (!req->oldptr)
        return 0;
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    const uint64_t endEpoch = __atomic_load_n(&display->fShotEpoch, __ATOMIC_ACQUIRE);
    const bool flipped = request.changed || (epoch & 1) != 0 || epoch != endEpoch;
    if (flipped) {
        read.header.flags |= GOP_SHOT_FLAG_FLIPPED;
        const size_t endIdx = req->oldidx;
        req->oldidx = headerIdx;
        const int headerError = SYSCTL_OUT(req, &read.header, sizeof read.header);
        req->oldidx = endIdx;
        if (headerError)
            return headerError;
        if (diagnose) {
            const gopshot::BusyReason reason = request.changed ? gopshot::BusyReason::scanoutChanged
                                             : (epoch & 1)     ? gopshot::BusyReason::oddEpoch
                                                               : gopshot::BusyReason::finalEpoch;
            const uint64_t endUs = nowUs();
            const auto wide = [](uint64_t value) { return static_cast<unsigned long long>(value); };
            const auto &before = dpuDiagnostics.before;
            const auto &after = dpuDiagnostics.after;
            erhai_log::logf("NativeGopDisplay: ",
                  "gop-shot flipped reason=%s count=%llu start-us=%llu end-us=%llu epoch=%llu/%llu bytes=%zu "
                  "before=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu "
                  "after=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu",
                  gopshot::busyReasonName(reason), wide(display->fShotBusy.record(reason)), wide(startUs), wide(endUs),
                  wide(epoch), wide(endEpoch), pixelBytes,
                  unsigned(before.available), before.surface ? "surface" : "boot", before.base, before.stride, before.state,
                  wide(before.flips), wide(before.reshows), wide(before.toBoot),
                  unsigned(after.available), after.surface ? "surface" : "boot", after.base, after.stride, after.state,
                  wide(after.flips), wide(after.reshows), wide(after.toBoot));
        }
    }
    return 0;
}

void NativeGopDisplay::registerShot()
{
    bzero(&fShotOid, sizeof fShotOid);
    fShotOid.oid_parent = &sysctl__machdep_children;
    fShotOid.oid_number = OID_AUTO;
    fShotOid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    fShotOid.oid_arg1 = this;
    fShotOid.oid_name = "native_gop_display_shot";
    fShotOid.oid_handler = shotSysctl;
    fShotOid.oid_fmt = "S,GopShotHeader";
    fShotOid.oid_descr = "Root-only native panel scanout debugging";
    fShotOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&fShotOid);
    fShotRegistered = true;
}

// The rows [y0, y1) and columns [x0, x1) of a source (its own coordinates, clipped to it) that a composition reads.
static void invalidateRows(const gopcompose::RowSource &source, int64_t x0, int64_t x1, int64_t y0, int64_t y1)
{
    x0 = gopcompose::max64(x0, 0);
    y0 = gopcompose::max64(y0, 0);
    x1 = gopcompose::min64(x1, source.width);
    y1 = gopcompose::min64(y1, source.height);
    if (x1 <= x0 || y1 <= y0)
        return;
    const unsigned pixelBytes = gopcompose::bytesPerPixel(source.format);
    if (x0 == 0 && uint64_t(x1) == source.width) {   // whole rows: one range
        invalidateForRead(source.bytes + uint64_t(y0) * source.rowBytes,
                          uint64_t(y1 - y0 - 1) * source.rowBytes + uint64_t(x1) * pixelBytes, false);
        return;
    }
    for (int64_t y = y0; y < y1; y++)
        invalidateForRead(source.bytes + uint64_t(y) * source.rowBytes + uint64_t(x0) * pixelBytes, uint64_t(x1 - x0) * pixelBytes, false);
}

void NativeGopDisplay::stopCopies()
{
    if (!fCopyLock)
        return;
    bool lightOnStop = false;
    IOLockLock(fCopyLock);
    __atomic_store_n(&fCopyStop, true, __ATOMIC_SEQ_CST);
    signalFenceAbortForPower(true);
    if (fPacing && fPacing->wakeBacklightGate.onShutdown())
        lightOnStop = fPacing->wakeBacklightGate.takePendingLight(
            fPanelPower.canPresent() && fBacklightCallout);
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockWakeup(fCopyLock, &fReadySlot, true);
    while (!fFenceThreadDone)
        IOLockSleep(fCopyLock, &fFenceThreadDone, THREAD_UNINT);
    while (!fCopyThreadDone)
        IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
    const bool left = fSlot.busy;
    const Job job = fSlot.job;
    fSlot = gopcompose::Slot();
    const bool leftReady = fReadySlot.busy;
    const Job readyJob = fReadySlot.item.job;
    fReadySlot = gopcompose::ReadySlot();
    IOLockUnlock(fCopyLock);
    if (lightOnStop)
        backlightCallout(true);
    if (left)
        releaseJob(job);
    if (leftReady)
        releaseJob(readyJob);
    setFlippedSurface(nullptr, {});
    clearAnchorCache();
    if (fAnchorLock) {
        IOLockFree(fAnchorLock);
        fAnchorLock = nullptr;
    }
    IOLockFree(fCopyLock);
    fCopyLock = nullptr;
    stopPool();
}

void NativeGopDisplay::poolWorkerMain(void *arg, wait_result_t)
{
    auto *worker = static_cast<PoolWorker *>(arg);
    worker->owner->poolWorkerLoop(worker);
    thread_terminate(current_thread());
}

void NativeGopDisplay::poolWorkerLoop(PoolWorker *worker)
{
    uint64_t seenGen = 0;
    IOLockLock(fPoolLock);
    for (;;) {
        while (!fPoolStop && fPoolGen == seenGen)
            IOLockSleep(fPoolLock, &fPoolGen, THREAD_UNINT);
        if (fPoolStop)
            break;
        seenGen = fPoolGen;
        const bool hasWork = worker->index < fPoolActiveCount;
        Band *band = hasWork ? fPoolBands[worker->index] : nullptr;
        IOLockUnlock(fPoolLock);

        if (band && band->shared && band->shared->base && band->shared->cursor)
            composeBand(band, worker->line, worker->row, worker->overlay);

        IOLockLock(fPoolLock);
        if (hasWork && fPoolPending && --fPoolPending == 0)
            IOLockWakeup(fPoolLock, &fPoolPending, true);
    }
    worker->done = true;
    IOLockWakeup(fPoolLock, &fPoolStop, true);
    IOLockUnlock(fPoolLock);
}

void NativeGopDisplay::startPool()
{
    if (fPoolLock || !fVideo.v_width)
        return;
    fPoolLock = IOLockAlloc();
    if (!fPoolLock)
        return;
    fPoolGen = 0;
    fPoolPending = 0;
    fPoolActiveCount = 0;
    fPoolHelperCount = 0;
    fPoolStop = false;
    const uint64_t lineBytes = uint64_t(fVideo.v_width) * 4;
    const uint64_t rowBytes = uint64_t(fVideo.v_width) * 8;
    for (unsigned i = 0; i < kPoolHelpers; ++i) {
        PoolWorker &w = fPoolWorkers[i];
        w = {};
        w.owner = this;
        w.index = i;
        w.line = static_cast<uint32_t *>(IOMalloc(lineBytes));
        w.row = static_cast<uint8_t *>(IOMalloc(rowBytes));
        w.overlay = static_cast<uint32_t *>(IOMalloc(lineBytes));
        if (!w.line || !w.row || !w.overlay) {
            if (w.line) IOFree(w.line, lineBytes);
            if (w.row) IOFree(w.row, rowBytes);
            if (w.overlay) IOFree(w.overlay, lineBytes);
            w = {};
            break;
        }
        thread_t thread = nullptr;
        if (kernel_thread_start(poolWorkerMain, &w, &thread) != KERN_SUCCESS) {
            IOFree(w.line, lineBytes);
            IOFree(w.row, rowBytes);
            IOFree(w.overlay, lineBytes);
            w = {};
            break;
        }
        thread_deallocate(thread);
        w.started = true;
        ++fPoolHelperCount;
    }
}

void NativeGopDisplay::stopPool()
{
    if (!fPoolLock)
        return;
    IOLockLock(fPoolLock);
    fPoolStop = true;
    IOLockWakeup(fPoolLock, &fPoolGen, false);
    for (;;) {
        bool anyRunning = false;
        for (unsigned i = 0; i < kPoolHelpers; ++i)
            if (fPoolWorkers[i].started && !fPoolWorkers[i].done)
                anyRunning = true;
        if (!anyRunning)
            break;
        IOLockSleep(fPoolLock, &fPoolStop, THREAD_UNINT);
    }
    IOLockUnlock(fPoolLock);
    IOLockFree(fPoolLock);
    fPoolLock = nullptr;
    const uint64_t lineBytes = uint64_t(fVideo.v_width) * 4;
    const uint64_t rowBytes = uint64_t(fVideo.v_width) * 8;
    for (unsigned i = 0; i < kPoolHelpers; ++i) {
        PoolWorker &w = fPoolWorkers[i];
        if (w.line) IOFree(w.line, lineBytes);
        if (w.row) IOFree(w.row, rowBytes);
        if (w.overlay) IOFree(w.overlay, lineBytes);
        w = {};
    }
    fPoolHelperCount = 0;
}

// A kept map let go: its memory's prepare() completed (the map's descriptor is the one prepared), the map and the surface released.
void NativeGopDisplay::dropSurfaceMap(SurfaceMap &entry)
{
    if (IOMemoryDescriptor *memory = entry.map->getMemoryDescriptor())
        memory->complete();
    entry.map->release();
    reinterpret_cast<OSObject *>(entry.surface)->release();
    entry = {};
}

void NativeGopDisplay::releaseSurfaceMaps()
{
    for (SurfaceMap &entry : fSurfaceMaps)
        if (entry.surface)
            dropSurfaceMap(entry);
}

// The row buffers (the panel's width) and the conversion tables, once.
bool NativeGopDisplay::ensureBuffers()
{
    if (fLine)
        return true;
    fRowBytes = fVideo.v_width * 8;
    fRow = static_cast<uint8_t *>(IOMalloc(fRowBytes));
    fOverlayRow = static_cast<uint32_t *>(IOMalloc(fVideo.v_width * 4));
    fTables = static_cast<gopcompose::Tables *>(IOMalloc(sizeof(gopcompose::Tables)));
    uint32_t *line = static_cast<uint32_t *>(IOMalloc(fVideo.v_width * 4));
    if (!fRow || !fOverlayRow || !fTables || !line) {
        if (fRow)
            IOFree(fRow, fRowBytes);
        if (fOverlayRow)
            IOFree(fOverlayRow, fVideo.v_width * 4);
        if (fTables)
            IOFree(fTables, sizeof(gopcompose::Tables));
        if (line)
            IOFree(line, fVideo.v_width * 4);
        fRow = nullptr;
        fOverlayRow = nullptr;
        fTables = nullptr;
        GOPLOG("no memory for the row buffers\n");
        return false;
    }
    IOLockLock(fCopyLock);
    const bool hdrActive = fHdrColorActive;
    fRgb10Dirty = false;
    IOLockUnlock(fCopyLock);
    fTables->init(fHdrEnabled, hdrActive);
    fLine = line;
    startPool();
    return true;
}

// A surface opened for one job: mapped (kept for the next jobs), prepared, its rows checked against its memory. base: layer 0 ('BGRA',
// 'RGhA', or 'b3a8''s colour plane), else layer 1 ('BGRA').
bool NativeGopDisplay::openSource(IOSurface *surface, gopcompose::RowSource *source, Mapped *mapped, bool base)
{
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    uint64_t rowBytes = ioSurfaceBytesPerRow(surface), offset = ioSurfaceBaseOffset(surface);
    const uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (base && format != fSurfaceFormat) {
        GOPLOG("surface %llux%llu row %llu offset %llu format %#x memory %p\n", width, height, rowBytes, offset, format, memory);
        for (uint32_t plane = 0, planes = ioSurfacePlaneCount(surface); plane < planes; plane++)
            GOPLOG(" plane %u: %llux%llu offset %llu row %llu element %llu\n", plane, ioSurfacePlaneWidth(surface, plane),
                  ioSurfacePlaneHeight(surface, plane), ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneBytesPerRow(surface, plane),
                  ioSurfacePlaneBytesPerElement(surface, plane));
        fSurfaceFormat = format;
    }
    // '&BGA' / '&RhA' / '&b38' (gopcompose::plainFormat) are read from plane 0 when uncompressed.
    const uint32_t readFormat = gopcompose::plainFormat(format);
    const bool lossless = format != readFormat;
    const uint32_t planes = ioSurfacePlaneCount(surface);
    const bool surfacePixelsUbwc = base && gpuFrameActive() && isSurfacePixelsCompressed(surface);
    const bool ubwcSuspect = base && ((format == gopcompose::kFormatBGRALossless && planes != 1) || surfacePixelsUbwc ||
                                     (surface == fFlippedSurface && fFlippedUbwc));
    const uint64_t pixelBytes = gopcompose::bytesPerPixel(readFormat);
    bool usable = base ? gopcompose::cpuReadableBaseLayout(format, planes, ubwcSuspect)
                       : (readFormat == gopcompose::kFormatBGRA);
    const bool tenBitPlane = (readFormat == gopcompose::kFormatB3A8 || readFormat == gopcompose::kFormatW30R ||
                              readFormat == gopcompose::kFormatL10R || readFormat == gopcompose::kFormatR10K);
    if (usable && (tenBitPlane || lossless)) {
        if (lossless && gpuFrameActive()) {
            const SurfacePixels px = planes >= 1 ? planePixels(surface, 0) : SurfacePixels{};
            usable = (format == gopcompose::kFormatBGRALossless ? planes == 1 : planes >= 1) &&
                     px.bytesPerPixel == pixelBytes && px.flagsBytesPerRow == 0;
            if (usable) {
                offset = px.offset;
                rowBytes = px.bytesPerRow;
            }
        } else if (readFormat == gopcompose::kFormatB3A8 || lossless) {
            usable = (format == gopcompose::kFormatBGRALossless ? planes == 1 : planes >= 1) &&
                     ioSurfacePlaneBytesPerElement(surface, 0) == pixelBytes;
            if (usable) {
                offset = ioSurfacePlaneOffset(surface, 0);
                rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
            }
        } else if (planes >= 1 && ioSurfacePlaneBytesPerElement(surface, 0) == 4) {
            offset = ioSurfacePlaneOffset(surface, 0);
            rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        }
    }
    if (!memory || !usable || !width || !height || width > 16384 || height > 16384 ||
        !gopcompose::surfaceRowsFit(memory->getLength(), offset, rowBytes, width * pixelBytes, height)) {
        static unsigned refused;
        if (refused++ < 8)
            GOPLOG("%s surface %llux%llu format %#x planes %u row %llu offset %llu (memory %llu bytes, layout=%s flip-ubwc=%u companion=%u) is not read\n", base ? "a frame" : "a cursor",
                  width, height, format, planes, rowBytes, offset, memory ? static_cast<uint64_t>(memory->getLength()) : 0ull,
                  ubwcSuspect ? "compressed-or-companion" : "unsupported", fFlipUbwc, ubwcSuspect);
        return false;
    }
    bool cached = false;
    const uint8_t *bytes = surfaceBytes(surface, memory, &cached);   // mapped and prepared once, kept for the next jobs
    if (!bytes) {
        GOPLOG("cannot map a %llux%llu surface\n", width, height);
        return false;
    }
    *source = {bytes + offset, rowBytes, static_cast<uint32_t>(width), static_cast<uint32_t>(height), readFormat};
    *mapped = {memory, cached};
    return true;
}

// Compose one row band using caller-owned pre-allocated row buffers (zero per-frame heap allocation on unscaled paths).
// Performs per-band DC CIVAC in parallel across workers before streaming rows into WC fScanout via a single-pass direct
// memcpy whenever a BGRA/'&BGA' row does not intersect the hardware cursor overlay.
void NativeGopDisplay::composeBand(Band *band, uint32_t *scratchLine, uint8_t *scratchRow, uint32_t *scratchOverlay)
{
    const BandJob &shared = *band->shared;
    const gopcompose::RowSource &base = *shared.base, &cursor = *shared.cursor;
    const bool haveBase = shared.haveBase, haveCursor = shared.haveCursor;
    const bool baseCached = shared.baseCached, cursorCached = shared.cursorCached;
    const gopcompose::Overlay &o = *shared.overlay;
    const Rect &onPanel = *shared.onPanel, &r = band->rect;
    const Job &job = *shared.job;
    if (r.empty())
        return;
    const uint64_t lineBytes = uint64_t(fVideo.v_width) * 4;
    const auto geometry = gopscale::resolve(job.geometry, base.width, base.height, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    const bool scaled = haveBase && !gopscale::identity(geometry, base.width, base.height, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    if (baseCached || cursorCached) {
        const uint64_t invStart = mach_absolute_time();
        if (haveBase && baseCached) {
            if (scaled) {
                const Rect b = gopcompose::intersect(r, geometry.destination);
                if (!b.empty()) {
                    const auto xx0 = gopscale::axis(b.x, geometry.destination.x, geometry.destination.w, geometry.source.x, geometry.source.w);
                    const auto xx1 = gopscale::axis(int32_t(b.right() - 1), geometry.destination.x, geometry.destination.w, geometry.source.x, geometry.source.w);
                    const auto yy0 = gopscale::axis(b.y, geometry.destination.y, geometry.destination.h, geometry.source.y, geometry.source.h);
                    const auto yy1 = gopscale::axis(int32_t(b.bottom() - 1), geometry.destination.y, geometry.destination.h, geometry.source.y, geometry.source.h);
                    invalidateRows(base, xx0.lo, int64_t(xx1.hi) + 1, yy0.lo, int64_t(yy1.hi) + 1);
                }
            } else {
                invalidateRows(base, r.x, r.right(), r.y, r.bottom());
            }
        }
        const Rect c = gopcompose::intersect(r, onPanel);
        if (haveCursor && cursorCached && !c.empty())
            invalidateRows(cursor, int64_t(c.x) - o.x, c.right() - o.x, int64_t(c.y) - o.y, c.bottom() - o.y);
        __asm__ volatile("dsb sy" ::: "memory");
        uint64_t invNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - invStart, &invNs);
        band->invalidateNs += invNs;
    }
    const uint64_t scratchBytes = scaled ? gopcompose::max64(fVideo.v_width, base.width) * 8 : uint64_t(fVideo.v_width) * 8;
    const uint64_t scaleBytes = scaled ? uint64_t(base.width) * 8 : 0;
    const uint64_t mapBytes = scaled ? uint64_t(fVideo.v_width) * sizeof(gopscale::Axis) : 0;
    auto *scaleRows = scaled ? static_cast<uint32_t *>(IOMalloc(scaleBytes)) : nullptr;
    auto *xmap = scaled ? static_cast<gopscale::Axis *>(IOMalloc(mapBytes)) : nullptr;
    gopscale::Rows scaleCache;
    if (scaleRows) {
        scaleCache.a = scaleRows;
        scaleCache.b = scaleRows + base.width;
    }
    if (xmap) {
        for (int32_t x = r.x; x < r.right(); ++x)
            if (x >= geometry.destination.x && x < geometry.destination.right())
                xmap[x] = gopscale::axis(x, geometry.destination.x, geometry.destination.w, geometry.source.x, geometry.source.w);
    }
    const bool reuse = !scaled && scratchLine && scratchRow && scratchOverlay;
    uint32_t *line = reuse ? scratchLine : static_cast<uint32_t *>(IOMalloc(lineBytes));
    uint8_t *scratch = reuse ? scratchRow : static_cast<uint8_t *>(IOMalloc(scratchBytes));
    uint32_t *overlayScratch = reuse ? scratchOverlay : static_cast<uint32_t *>(IOMalloc(lineBytes));
    if (!line || !scratch || !overlayScratch || (scaled && (!scaleRows || !xmap))) {
        if (scaleRows) IOFree(scaleRows, scaleBytes);
        if (xmap) IOFree(xmap, mapBytes);
        if (!reuse) {
            if (line) IOFree(line, lineBytes);
            if (scratch) IOFree(scratch, scratchBytes);
            if (overlayScratch) IOFree(overlayScratch, lineBytes);
        }
        band->aborted = true;
        return;
    }
    const bool splitTiming = fCopyAB;
    const bool directBgra = !splitTiming && !scaled && haveBase && base.format == gopcompose::kFormatBGRA &&
                            r.x >= 0 && r.w > 0 && static_cast<uint64_t>(r.right()) <= base.width;
    const bool cursorTouchesBandX = haveCursor && !onPanel.empty() && r.right() > onPanel.x && r.x < onPanel.right();
    const uint64_t bandStart = mach_absolute_time();
    uint64_t mark = bandStart;
    const size_t copyBytes = static_cast<size_t>(r.w) * 4;
    for (int32_t y = r.y; y < r.bottom(); y++) {
        if (job.refresh && __atomic_load_n(&fAbortSerial, __ATOMIC_ACQUIRE) == job.serial) {
            band->aborted = true;
            break;
        }
        const bool rowHasCursor = cursorTouchesBandX && y >= onPanel.y && y < onPanel.bottom();
        if (directBgra && !rowHasCursor && y >= 0 && static_cast<uint32_t>(y) < base.height) {
            memcpy(fScanout + uint64_t(y) * fVideo.v_rowBytes + uint64_t(r.x) * 4,
                   base.bytes + uint64_t(y) * base.rowBytes + uint64_t(r.x) * 4, copyBytes);
            continue;
        }
        uint32_t count = 0;
        if (scaled)
            gopscale::row(line, scratch, y, r.x, static_cast<int32_t>(r.right()), base, geometry, xmap, scaleCache, *fTables);
        else
            count = gopcompose::readBaseSpan(line, scratch, y, r.x, static_cast<int32_t>(r.right()), haveBase ? &base : nullptr);
        if (splitTiming) {
            const uint64_t now = mach_absolute_time();
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - mark, &ns);
            band->readNs += ns;
            mark = now;
        }
        if (!scaled)
            gopcompose::convertBaseSpan(line, scratch, r.x, static_cast<int32_t>(r.right()), count, haveBase ? &base : nullptr, *fTables);
        if (rowHasCursor)
            gopcompose::blendOverlayRow(line, overlayScratch, y, r.x, static_cast<int32_t>(r.right()), &cursor, o, onPanel);
        if (splitTiming) {
            const uint64_t now = mach_absolute_time();
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - mark, &ns);
            band->convertNs += ns;
            mark = now;
        }
        memcpy(fScanout + uint64_t(y) * fVideo.v_rowBytes + uint64_t(r.x) * 4, line + r.x, copyBytes);
        if (splitTiming) {
            const uint64_t now = mach_absolute_time();
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - mark, &ns);
            band->writeNs += ns;
            mark = now;
        }
    }
    // Drain WC stores before announcing completion so scanout sees every written row in order.
    __asm__ volatile("dsb sy" ::: "memory");
    if (!splitTiming) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - bandStart, &ns);
        band->writeNs += ns;
    }
    if (scaleRows) IOFree(scaleRows, scaleBytes);
    if (xmap) IOFree(xmap, mapBytes);
    if (!reuse) {
        IOFree(line, lineBytes);
        IOFree(scratch, scratchBytes);
        IOFree(overlayScratch, lineBytes);
    }
}

// A plan's rectangles into the boot framebuffer (the copy thread): per row, layer 0's part read in one run and converted (black where
// it has no pixel), layer 1's glyph blended over it, the row written at once (the framebuffer is write-combined). A plan for the whole
// panel is a frame: its time, statistics and thumbnail are the periodic line's; a cursor plan redraws the cursor's old and new
// rectangles only (the cursor line's time). A refresh stops at the next row when a swap asks (fAbortSerial): true then.
bool NativeGopDisplay::compose(const gopcompose::Plan &plan, const Job &job, IOSurface *base, const Pointer &pointer, bool *copied)
{
    const gopcompose::Overlay &o = pointer.overlay;
    const Rect &onPanel = pointer.onPanel;
    *copied = false;
    if (!fScanout || !plan.count || !ensureBuffers())
        return true;
    const bool full = plan.full, refresh = job.refresh;
    uint64_t partialLaps = 0;
    uint64_t &prepareNs = full ? fPrepareNs : partialLaps, &readNs = full ? fReadNs : partialLaps;
    uint64_t &convertNs = full ? fConvertNs : partialLaps, &writeNs = full ? fWriteNs : partialLaps;
    const uint64_t abReadBefore = readNs;   // copy-ab: this copy's own read time
    const uint64_t began = mach_absolute_time();
    uint64_t mark = began, now;
    auto lap = [&](uint64_t &total) {
        now = mach_absolute_time();
        uint64_t ns;
        absolutetime_to_nanoseconds(now - mark, &ns);
        total += ns;
        mark = now;
    };
    const bool first = full && !refresh && base && !fCopies && fSurfaceFormat == 0;
    gopcompose::RowSource baseRows, cursorRows;
    Mapped baseMap = {}, cursorMap = {};
    const bool haveBase = base && openSource(base, &baseRows, &baseMap, true);
    bool haveCursor = !onPanel.empty();
    if (haveCursor && pointer.scaled)
        cursorRows = {static_cast<const uint8_t *>(pointer.scaled->getBytesNoCopy()), kPointerMax * 4,
                      uint32_t(o.glyph.w), uint32_t(o.glyph.h), gopcompose::kFormatBGRA};
    else if (haveCursor && !openSource(pointer.surface, &cursorRows, &cursorMap, false))
        return true;
    if (base && !haveBase) return true;
    const auto geometry = gopscale::resolve(job.geometry, baseRows.width, baseRows.height,
                                            uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    const bool scaled = haveBase && !gopscale::identity(geometry, baseRows.width, baseRows.height,
                                                        uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    lap(prepareNs);
    FrameStats stats = {};
    bool thumb = full && fThumbPeriod && (fThumbNext ? mach_absolute_time() >= fThumbNext : !refresh);
    if (thumb && !fThumbLuma) {
        fThumbLuma = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        fThumbCount = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        if (!fThumbLuma || !fThumbCount) {
            if (fThumbLuma)
                IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
            if (fThumbCount)
                IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
            fThumbLuma = fThumbCount = nullptr;
            fThumbPeriod = 0;
            GOPLOG("no memory for the thumbnail; thumbnails off\n");
            thumb = false;
        }
    }
    if (thumb) {
        bzero(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
        bzero(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    }
    // Only sample the frame when actually needed (boot first-lit check, periodic thumbnail, or non-BGRA bring-up log):
    // reading 427,200 uncached pixels back from WC fScanout on every desktop frame stalled ~25-35 ms/frame.
    const bool sample = full && (thumb || !fFirstLitLogged ||
                                 (!refresh && haveBase && baseRows.format != gopcompose::kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0)));
    const uint64_t width = fVideo.v_width, height = fVideo.v_height;
    bool aborted = false;
    unsigned workerCount = __atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE);
    if (workerCount < 1 || workerCount > 6)
        workerCount = 4;
    const unsigned maxPoolWorkers = fPoolLock && fPoolHelperCount ? (1u + fPoolHelperCount) : 1u;
    const unsigned effectiveWorkers = workerCount < maxPoolWorkers ? workerCount : maxPoolWorkers;
    // Order plan rectangles top-to-bottom (at most 3 rects).
    Rect sortedRects[3] = {};
    unsigned rectCount = plan.count <= 3 ? plan.count : 3;
    for (unsigned i = 0; i < rectCount; ++i)
        sortedRects[i] = plan.rect[i];
    for (unsigned i = 1; i < rectCount; ++i) {
        const Rect key = sortedRects[i];
        unsigned j = i;
        while (j > 0 && sortedRects[j - 1].y > key.y) {
            sortedRects[j] = sortedRects[j - 1];
            --j;
        }
        sortedRects[j] = key;
    }
    uint64_t frameInvNs = 0;
    bool didBand = false;
    const BandJob shared{&baseRows, &cursorRows, haveBase, haveCursor, baseMap.cached, cursorMap.cached, &o, &onPanel, &job};
    for (unsigned ri = 0; ri < rectCount && !aborted; ++ri) {
        const Rect &r = sortedRects[ri];
        if (r.empty())
            continue;
        didBand = true;
        if (effectiveWorkers <= 1 || r.h < kParallelMinRows) {
            Band band{&shared, r};
            composeBand(&band, fLine, fRow, fOverlayRow);
            if (band.invalidateNs > frameInvNs) frameInvNs = band.invalidateNs;
            readNs += band.readNs;
            convertNs += band.convertNs;
            writeNs += band.writeNs;
            aborted |= band.aborted;
            continue;
        }
        const unsigned n = gopcopy::sliceCount(r.y, static_cast<int32_t>(r.bottom()), effectiveWorkers);
        Band bands[kPoolHelpers + 1] = {};
        const unsigned helpers = n > 1 ? (n - 1) : 0;
        for (unsigned j = 0; j < n; ++j) {
            const gopcopy::RowSlice slice = gopcopy::sliceAt(r.y, static_cast<int32_t>(r.bottom()), n, j);
            bands[j] = {&shared, {r.x, slice.y0, r.w, slice.y1 - slice.y0}};
        }
        if (helpers) {
            IOLockLock(fPoolLock);
            fPoolActiveCount = helpers;
            fPoolPending = helpers;
            for (unsigned j = 0; j < helpers; ++j)
                fPoolBands[j] = &bands[j + 1];
            ++fPoolGen;
            IOLockWakeup(fPoolLock, &fPoolGen, false);
            IOLockUnlock(fPoolLock);
        }
        composeBand(&bands[0], fLine, fRow, fOverlayRow);
        if (helpers) {
            IOLockLock(fPoolLock);
            while (fPoolPending)
                IOLockSleep(fPoolLock, &fPoolPending, THREAD_UNINT);
            for (unsigned j = 0; j < helpers; ++j)
                fPoolBands[j] = nullptr;
            fPoolActiveCount = 0;
            IOLockUnlock(fPoolLock);
        }
        uint64_t rectInvMax = 0;
        for (unsigned j = 0; j < n; ++j) {
            if (bands[j].invalidateNs > rectInvMax) rectInvMax = bands[j].invalidateNs;
            readNs += bands[j].readNs;
            convertNs += bands[j].convertNs;
            writeNs += bands[j].writeNs;
            aborted |= bands[j].aborted;
        }
        frameInvNs += rectInvMax;
    }
    if ((baseMap.cached || cursorMap.cached) && didBand) {
        fInvalidateNs += frameInvNs;
        fInvalidates++;
    }
    if (sample && !aborted) {
        __asm__ volatile("dsb sy" ::: "memory");
        const bool sampleFromBase = !scaled && haveBase && baseRows.format == gopcompose::kFormatBGRA &&
                                    !haveCursor && width <= baseRows.width && height <= baseRows.height;
        for (uint64_t y = 0; y < height; y += kSampleStep) {
            const uint32_t *row = sampleFromBase
                                      ? reinterpret_cast<const uint32_t *>(baseRows.bytes + y * baseRows.rowBytes)
                                      : reinterpret_cast<const uint32_t *>(fScanout + y * fVideo.v_rowBytes);
            sampleRow(row, nullptr, 4, y, width, height, stats, thumb);
        }
    }
    if (plan.damage && !refresh && !aborted && haveBase)   // a frame from its region: what it left out must still be on the panel
        auditDamage(plan, baseRows, baseMap.cached, onPanel);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    ERHAI_TRACE(fTrace, kErhaiTraceComposeDone, uint32_t(job.content),
                ns / 1000ull > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(ns / 1000ull),
                (full ? 1u : 0u) | (plan.damage ? 2u : 0u) | (refresh ? 4u : 0u) | (aborted ? 8u : 0u) |
                    ((plan.count & 0xffu) << 8) | ((effectiveWorkers & 0xffu) << 16));
    if (aborted)   // no statistics, no thumbnail (it is taken again)
        return true;
    *copied = didBand;
    if (plan.damage) {   // a frame (or its refresh) from its damage: the damage line's figures
        if (refresh) {
            fDamageRefreshes++;
            return false;
        }
        fDamageCopies++;
        fDamageNs += ns;
        if (ns > fDamageMaxNs)
            fDamageMaxNs = ns;
        fDamagePixels += uint64_t(gopcompose::planArea(plan));
        return false;
    }
    if (!full) {
        fCursorJobs++;
        fCursorNs += ns;
        if (ns > fCursorMaxNs)
            fCursorMaxNs = ns;
        return false;
    }
    fCopies++;
    fCopyNs += ns;
    if (ns > fCopyMaxNs)
        fCopyMaxNs = ns;
    if (fCopyAB && haveBase) {
        const unsigned m = baseMap.cached ? 1 : 0;
        fAbReads[m]++;
        fAbReadNs[m] += readNs - abReadBefore;
        fAbCopyNs[m] += ns;
    }
    const uint32_t format = haveBase ? baseRows.format : 0;
    if (first && haveBase)
        GOPLOG("first copy %llux%llu format %#x into the framebuffer in %llu us\n", width, height, format, ns / 1000);
    if (thumb) {
        logThumbnail(stats, width, height, format, refresh);
        uint64_t period;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(fThumbPeriod) * 1000000000ULL, &period);
        fThumbNext = mach_absolute_time() + period;
        fThumbRequested = false;
        if (fThumbLimit && ++fThumbsTaken >= fThumbLimit) {
            fThumbPeriod = 0;
            GOPLOG("%u thumbnails taken, no more this boot (native-gop-display-thumbs)\n", fThumbsTaken);
        }
    }
    if (refresh)
        return false;
    if (stats.samples) {
        const uint64_t samples = stats.samples;
        fLastLitPerMille = stats.lit * 1000 / samples;
        fLastMean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
        fLastCenter = stats.centre;
        if (!fFirstLitLogged && fLastLitPerMille >= 500) {   // the login window (or a desktop) reached the panel
            fFirstLitLogged = true;
            uint64_t nowNs = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
            const uint64_t nowMs = nowNs / 1000000ull;
            GOPLOG("first lit frame: frame %llu, %llu.%llu%% non-black, mean #%06llx, at %llu ms (%llu ms after the first frame)\n", fFrames,
                  fLastLitPerMille / 10, fLastLitPerMille % 10, fLastMean, nowMs,
                  fFirstFrameMs && nowMs >= fFirstFrameMs ? nowMs - fFirstFrameMs : 0);
        }
        if (haveBase && format != gopcompose::kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0))
            GOPLOG("frame %llu: %llu of %llu sampled pixels non-black, %llu nonzero in the source, centre #%06x\n", fFrames,
                  stats.lit, stats.samples, stats.raw, stats.centre);
    }
    return false;
}

// After a frame composed from its damage (the copy thread, its surface still prepared): kAuditPoints panel pixels outside the plan's
// rectangles and the cursor's old and new ones (GopCompose.h auditPoints) must show what the new frame has there, since its dirty
// region said nothing changed there. Each point's base pixel is read and converted as compose() does and compared with the boot
// framebuffer (one uncached load each way: some 20 us for the lot; copy mode bit 1 invalidates the pixel's line first). A difference
// sets fAuditFailedNow (runJob turns damage off).
void NativeGopDisplay::auditDamage(const gopcompose::Plan &plan, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow)
{
    Rect exclude[5];
    unsigned excluded = 0;
    for (unsigned i = 0; i < plan.count && i < 3; i++)
        exclude[excluded++] = plan.rect[i];
    exclude[excluded++] = fPanel.cursor;   // not committed yet: where the cursor was drawn before this job
    exclude[excluded++] = cursorNow;
    const gopcompose::AuditPoints points = gopcompose::auditPoints(fAuditState, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height),
                                                                  exclude, excluded);
    unsigned bad = 0;
    for (unsigned i = 0; i < points.count; i++) {
        const int32_t x = points.x[i], y = points.y[i];
        if (cached && uint32_t(x) < base.width && uint32_t(y) < base.height)   // copy mode bit 1: this pixel from memory, as the rows were
            invalidateForRead(base.bytes + uint64_t(y) * base.rowBytes + uint64_t(x) * gopcompose::bytesPerPixel(base.format),
                              gopcompose::bytesPerPixel(base.format));
        const uint32_t count = gopcompose::readBaseSpan(fLine, fRow, y, x, x + 1, &base);
        gopcompose::convertBaseSpan(fLine, fRow, x, x + 1, count, &base, *fTables);
        const uint32_t wanted = fLine[x];
        const uint32_t shown = reinterpret_cast<const volatile uint32_t *>(fScanout + uint64_t(y) * fVideo.v_rowBytes)[x];
        if (shown != wanted && !bad++) {
            fAuditX = x;
            fAuditY = y;
            fAuditShown = shown;
            fAuditWanted = wanted;
        }
    }
    fAuditSamples += points.count;
    fAuditMismatches += bad;
    if (bad) {
        fAuditFailedNow = true;
        fAuditBad = bad;
        fAuditCount = points.count;
    }
}

// One sampled row (every kSampleStep-th pixel of LINE, 0xAARRGGBB as written to the panel) into STATS, and into the thumbnail's cells.
// SOURCE, when given, is the row before conversion (PIXELBYTES a pixel), for the count of nonzero source pixels; else LINE's own.
void NativeGopDisplay::sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width,
                                 uint64_t height, FrameStats &stats, bool thumb)
{
    const uint64_t centreY = height / 2 / kSampleStep * kSampleStep, centreX = width / 2 / kSampleStep * kSampleStep;
    const uint64_t cellRow = y * kThumbRows / height;
    for (uint64_t x = 0; x < width; x += kSampleStep) {
        const uint32_t pixel = line[x];
        const uint32_t red = pixel >> 16 & 255, green = pixel >> 8 & 255, blue = pixel & 255;
        stats.samples++;
        stats.red += red;
        stats.green += green;
        stats.blue += blue;
        const uint32_t brightest = red > green ? (red > blue ? red : blue) : (green > blue ? green : blue);
        stats.lit += brightest > 8;   // "non-black": any channel above 8 of 255
        if (source)
            stats.raw += pixelBytes == 8 ? *reinterpret_cast<const uint64_t *>(source + x * 8) != 0
                                         : *reinterpret_cast<const uint32_t *>(source + x * 4) != 0;
        else
            stats.raw += (pixel & 0xffffff) != 0;
        if (y == centreY && x == centreX)
            stats.centre = pixel & 0xffffff;
        if (thumb) {
            const uint64_t cell = cellRow * kThumbCols + x * kThumbCols / width;
            fThumbLuma[cell] += (54 * red + 183 * green + 19 * blue) >> 8;   // Rec. 709 luma weights, sum 256
            fThumbCount[cell]++;
        }
    }
}

// The thumbnail: a header with what the frame is, then kThumbRows lines of kThumbCols characters, each cell's mean luma (0..255) as
// one of " .:-=+*#%@" (dark to bright), as composed: the cursor is in it (since 2026-11-12).
void NativeGopDisplay::logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh)
{
    static const char kRamp[] = " .:-=+*#%@";
    const uint64_t samples = stats.samples ? stats.samples : 1, perMille = stats.lit * 1000 / samples;
    const uint64_t mean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
    const char code[5] = {static_cast<char>(format >> 24), static_cast<char>(format >> 16), static_cast<char>(format >> 8),
                          static_cast<char>(format), 0};
    GOPLOG("thumb frame %llu%s: %llux%llu '%s', %llu.%llu%% non-black, mean #%06llx, centre #%06x, %ux%u cells of "
          "%llux%llu px, ramp \" .:-=+*#%%@\"\n", fFrames, refresh ? " (screen unchanged)" : "", width, height, code, perMille / 10,
          perMille % 10, mean, stats.centre, kThumbCols, kThumbRows, width / kThumbCols, height / kThumbRows);
    char text[kThumbCols + 1];
    for (unsigned row = 0; row < kThumbRows; row++) {
        for (unsigned column = 0; column < kThumbCols; column++) {
            const unsigned cell = row * kThumbCols + column;
            const uint32_t luma = fThumbCount[cell] ? fThumbLuma[cell] / fThumbCount[cell] : 0;
            text[column] = kRamp[luma * 10 / 256];
        }
        text[kThumbCols] = 0;
        GOPLOG("thumb %02u |%s|\n", row, text);
    }
}

static bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
    OSNumber *number = OSNumber::withNumber(value, bits);
    bool done = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return done;
}

static bool appendString(OSDictionary *dictionary, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    bool done = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return done;
}

static bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value)
{
    bool done = value && dictionary->setObject(key, value);
    OSSafeReleaseNULL(value);
    return done;
}

static OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *dictionary = OSDictionary::withCapacity(3);
    if (dictionary && !(appendNumber(dictionary, "X", x) && appendNumber(dictionary, "Y", y)))
        OSSafeReleaseNULL(dictionary);
    return dictionary;
}

// IOAVTiming describes the full uncompressed raster. DpuModes.h describes each compressed DSI link.
static bool appendTiming(OSArray *timings, OSArray *colors, uint32_t id, uint32_t score, uint32_t width, uint32_t height,
                         unsigned hz, const pianodpu::Mode *mode)
{
    const uint32_t hsync = mode ? mode->hsync : 32, hbp = mode ? mode->hbp : 80, hfp = mode ? mode->hfp : 48;
    const uint32_t vsync = mode ? mode->vsync : 6, vbp = mode ? mode->vbp : 14, vfp = mode ? mode->vfp : 3;
    const uint32_t htotal = width + hsync + hbp + hfp, vtotal = height + vsync + vbp + vfp;
    uint8_t data[80] = {};
    at<uint32_t>(data, 4) = htotal;
    at<uint32_t>(data, 8) = width;
    at<uint32_t>(data, 12) = hsync;
    at<uint32_t>(data, 16) = hbp;
    at<uint32_t>(data, 20) = hfp;
    at<uint32_t>(data, 28) = 1;
    at<uint32_t>(data, 36) = vtotal;
    at<uint32_t>(data, 40) = height;
    at<uint32_t>(data, 44) = vsync;
    at<uint32_t>(data, 48) = vbp;
    at<uint32_t>(data, 52) = vfp;
    at<uint32_t>(data, 56) = hz << 16;
    at<uint32_t>(data, 68) = htotal * vtotal * hz;
    OSObject *timing = ioavTimingWithData(data, 2, 4);
    if (!timing)
        return false;
    at<uint64_t>(timing, kElementID) = id;
    at<uint32_t>(timing, kElementScore) = score;
    ioavTimingSetColorElements(timing, colors);
    const bool ok = timings->setObject(timing);
    timing->release();
    return ok;
}

IOReturn NativeGopDisplay::setPianoDpuMode(unsigned hz, unsigned &verifiedHz)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction("PianoDpuMode", false, reinterpret_cast<void *>(uintptr_t(hz)), &verifiedHz, nullptr, nullptr)
               : kIOReturnNotReady;
}

// All timings share one 8-bit SDR sRGB color element.
bool NativeGopDisplay::createDisplayAttributes()
{
    if (fDpuModeHz) {
        using namespace pianodpu::modes;
        IOReturn status = kIOReturnUnsupported;
        unsigned verifiedHz = 0;
        if (fVideo.v_width == pianodpu::kPanelWidth && fVideo.v_height == pianodpu::kPanelHeight) {
            // The survey and flip ladder run on separate threads. Verify scanout before the family registers us.
            for (unsigned attempt = 0; attempt < 80; ++attempt) {
                status = setPianoDpuMode(fDpuModeHz, verifiedHz);
                if (status != kIOReturnNotReady)
                    break;
                IOSleep(50);
            }
        }
        if (status == kIOReturnOffline) {
            GOPLOG("M3: scanout recovery could not be verified\n");
            return false;
        }
        if (status == kIOReturnSuccess || status == kIOReturnAborted) {
            if (!verifiedHz) return false;
            fRefreshHz = verifiedHz;
            fRefreshContract = true;
        } else {
            if (fDpuModeHz != kBootModeHz) {
                if (fDpuModeHz != kInheritedModeHz) {
                    if (fDpuModeHz == kHighModeHz)
                        fAllow144Hz = false;
                    GOPLOG("M3 initial %u Hz mode could not be verified (%#x); falling back to %u Hz\n",
                           fDpuModeHz, status, kInheritedModeHz);
                    unsigned fallbackHz = 0;
                    IOReturn fbStatus = kIOReturnUnsupported;
                    if (fVideo.v_width == pianodpu::kPanelWidth && fVideo.v_height == pianodpu::kPanelHeight) {
                        fbStatus = setPianoDpuMode(kInheritedModeHz, fallbackHz);
                    }
                    if (fbStatus == kIOReturnOffline) {
                        GOPLOG("M3: 120 Hz fallback recovery could not be verified\n");
                        return false;
                    }
                    if ((fbStatus == kIOReturnSuccess || fbStatus == kIOReturnAborted) && fallbackHz) {
                        fDpuModeHz = kInheritedModeHz;
                        fRefreshHz = fallbackHz;
                        fRefreshContract = true;
                    } else {
                        fDpuModeHz = 0;
                        fRefreshHz = kInheritedModeHz;
                        GOPLOG("M3 120 Hz fallback refused (%#x), publishing the boot profile's %u Hz single timing\n",
                               fbStatus, fRefreshHz);
                    }
                } else {
                    fDpuModeHz = 0;
                    fRefreshHz = kInheritedModeHz;
                    GOPLOG("M3 initial %u Hz mode could not be verified (%#x), publishing the boot profile's %u Hz single timing\n",
                           kInheritedModeHz, status, fRefreshHz);
                }
            } else {
                fDpuModeHz = 0;
                GOPLOG("M3 initial 60 Hz mode refused (%#x), publishing the boot profile's single timing\n", status);
            }
        }
    }
    // native-gop-display-120: IOMFBDisplayRefresh first (start_hardware runs before the family registers us; WindowServer reads it once,
    // in AppleDisplay::update_display_limits), so a refusal can still fall back to the old 60 Hz contract before any timing is published.
    if (fRefreshContract) {
        uint64_t words[goprefresh::kWords] = {};
        const bool vrr = fVrrMinHz >= 24 && fVrrMinHz < fRefreshHz;
        get_timing_attributes_gated(reinterpret_cast<IOMFB::RefreshTimingAttributes *>(words), false);
        const bool published = iomfbSetDisplayRefreshProperties(this);
        if (vrr) {
            GOPLOG("refresh contract: VRR %u..%u Hz: timing element %u<<16, IOMFBDisplayRefresh %s (min %#llx/%llu ns/%llu ticks, "
                   "max %#llx/%llu ns/%llu ticks, step %#llx/%llu ticks), VBL tick on absolute deadlines\n",
                   fVrrMinHz, fRefreshHz, fRefreshHz, published ? "published" : "NOT published",
                   static_cast<unsigned long long>(words[goprefresh::kMinFixed]),
                   static_cast<unsigned long long>(goprefresh::periodNs(fRefreshHz)),
                   static_cast<unsigned long long>(words[goprefresh::kMinAbs]),
                   static_cast<unsigned long long>(words[goprefresh::kMaxFixed]),
                   static_cast<unsigned long long>(goprefresh::periodNs(fVrrMinHz)),
                   static_cast<unsigned long long>(words[goprefresh::kMaxAbs]),
                   static_cast<unsigned long long>(words[goprefresh::kStepFixed]),
                   static_cast<unsigned long long>(words[goprefresh::kStepAbs]));
        } else {
            GOPLOG("refresh contract: %u Hz: timing element %u<<16, IOMFBDisplayRefresh %s (min = max interval %#llx 32.32 s = %llu ns, %llu "
                   "mach ticks; step 0), VBL tick on absolute deadlines\n", fRefreshHz, fRefreshHz, published ? "published" : "NOT published",
                   static_cast<unsigned long long>(words[goprefresh::kMinFixed]),
                   static_cast<unsigned long long>(goprefresh::periodNs(fRefreshHz)), static_cast<unsigned long long>(words[goprefresh::kMinAbs]));
        }
        if (!published) {   // never a half-told rate: the old contract whole (60 Hz timing, the family's slot, the relative tick)
            if (fDpuModeHz)
                return false;
            fRefreshContract = false;
            fRefreshHz = 60;
            GOPLOG("refresh contract refused: back to 60 Hz\n");
        }
    }
    uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    const bool nativePanel = !fExternal && width == pianodpu::kPanelWidth && height == pianodpu::kPanelHeight;
    // Publish 2 TimingElements (120 Hz default / highest score, 60 Hz) — both share rate group 0
    // (pure VFP switch, zero DCS writes). 144 Hz stays opt-in behind native-gop-display-144=1.
    const bool multiMode = nativePanel && fRefreshContract && fAllowMultiModes;
    fModeTable = goprefresh::buildPanelModeTable(multiMode, fRefreshHz, fAllow144Hz || fRefreshHz == goprefresh::kHighPickerHz);
    fTimingID = fModeTable.timingId(fModeTable.defaultIndex, kTimingID);
    bool done = false;
    OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3);
    OSDictionary *whitePoint = point(gopcolor::kDisplayP3WhiteD65.x, gopcolor::kDisplayP3WhiteD65.y);
    OSDictionary *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(5);
    OSDictionary *scalingLimits = OSDictionary::withCapacity(2), *numLayers = OSDictionary::withCapacity(1);
    OSArray *colors = OSArray::withCapacity(fHdrEnabled ? 2 : 1), *timings = OSArray::withCapacity(fModeTable.count), *timingColors = OSArray::withCapacity(fHdrEnabled ? 2 : 1);
    OSObject *color = ioavColorWithCapabilities(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
    OSObject *colorHdr = fHdrEnabled ? ioavColorWithCapabilities(2, 10, 0, 0, 2, 9, false, nullptr, nullptr, nullptr, nullptr) : nullptr;
    do {
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits || !scalingLimits || !numLayers || !colors ||
            !timings || !timingColors || !color || (fHdrEnabled && !colorHdr))
            break;
        at<uint64_t>(color, kElementID) = kColorID;
        at<uint32_t>(color, kElementScore) = kColorID;
        if (!colors->setObject(color) || !timingColors->setObject(color))
            break;
        if (fHdrEnabled && colorHdr) {
            at<uint64_t>(colorHdr, kElementID) = kColorHdrID;
            at<uint32_t>(colorHdr, kElementScore) = kColorHdrID;
            if (!colors->setObject(colorHdr) || !timingColors->setObject(colorHdr))
                break;
        }
        // Always publish real CSOT O81 panel blanking (vtotal=2310, 628 us VBlank at 120 Hz)
        // for the internal panel even when piano-dpu-modes=0 (B18).
        uint32_t modeIndex = 0;
        for (; modeIndex < fModeTable.count; ++modeIndex) {
            const uint32_t hz = fModeTable.hz[modeIndex];
            const auto *mode = nativePanel ? pianodpu::modes::modeByHz(hz) : nullptr;
            if (!appendTiming(timings, timingColors, fModeTable.timingId(modeIndex, kTimingID),
                              fModeTable.score(modeIndex), width, height, hz, mode))
                break;
        }
        if (modeIndex < fModeTable.count)
            break;
        // The serial number is the size: WindowServer keeps the chosen mode per display identity. LegacyManufacturerID is the EDID
        // vendor code of the three letters ("XMI": 24 << 10 | 13 << 5 | 9 = 0x61a9), what a panel's EDID gives IOMFB and what
        // CGDisplayVendorNumber returns (0 without it).
        // macOS 27.3 SkyLight.framework (process_display_connect) sets vendor 0x610 on built-in displays and decodes
        // ProductAttributes.ProductID only when (val & 0xff) == 'A' followed by little-endian ASCII decimal digits;
        // numeric 0x8750 falls back ("Using Gestalt Model ID") to panel ID 0xa049 and skips DisplayProductID-8750.
        // External displays keep their numeric EDID product ID.
        const uint64_t productID = fExternal ? pianodp::kFakeProductId : fBuiltin ? pianodpu::kBuiltinProductId : pianodpu::kProductId;
        if (!(appendString(product, "ManufacturerID", "XMI") && appendNumber(product, "LegacyManufacturerID", 0x61a9) &&
              appendNumber(product, "ProductID", productID, fBuiltin && !fExternal ? 64 : 32) &&
              appendNumber(product, "SerialNumber", width << 16 | height) &&
              appendString(product, "ProductName", fExternal ? pianodp::kFakeProductName : "Xiaomi Pad 7 Pro") &&
              appendNumber(product, "WeekOfManufacture", 1) && appendNumber(product, "YearOfManufacture", 2025)))
            break;
        // Display P3 wide-gamut CIE 1931 xy primaries (16.16 fixed-point, matching erhai 1fa90567).
        if (!(appendDictionary(chromaticity, "Red", point(gopcolor::kDisplayP3Red.x, gopcolor::kDisplayP3Red.y)) &&
              appendDictionary(chromaticity, "Green", point(gopcolor::kDisplayP3Green.x, gopcolor::kDisplayP3Green.y)) &&
              appendDictionary(chromaticity, "Blue", point(gopcolor::kDisplayP3Blue.x, gopcolor::kDisplayP3Blue.y))))
            break;
        if (!appendNumber(whitePoint, "Gamma", 144179))   // 2.2
            break;
        if (!(attributes->setObject("SupportsPQEOTF", fHdrEnabled ? kOSBooleanTrue : kOSBooleanFalse) &&
              attributes->setObject("SupportsBT2020RGB", fHdrEnabled ? kOSBooleanTrue : kOSBooleanFalse) &&
              attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", (fWidthMM + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", (fHeightMM + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", width) && appendNumber(attributes, "NativeFormatVerticalPixels", height) &&
              appendNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(width) << 16) / height)))
            break;
        if (!(appendString(transport, "Upstream", "Other") && appendString(transport, "Downstream", "Other")))
            break;
        const uint64_t maxSrcTotal = fExternal ? 0 : uint64_t(pianodpu::kRenderMaxWidth) * pianodpu::kRenderMaxHeight;
        const uint64_t maxCompressedBytes = (!fExternal && fFlipUbwc && fFlipUbwcAdv) ? uint64_t(pianodpu::kSmmuSlotBytes) : 0ULL;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) && appendNumber(sourceLimits, "MaxSrcBufferHeight", 16384) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", 8192) && appendNumber(sourceLimits, "MaxSrcRectTotal", maxSrcTotal) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", maxCompressedBytes)))
            break;
        // On 27.3 built-in flip mode:
        //   - piano-dpu-multilayer=1 (or native-gop-display-layers=3): publish MaxNumLayers=3 + IOMFBRGBMultiPlaneSupportKey=true
        //     + IOMFBDisableFlip=true + per-pipe limits [primary, overlay, cursor, 0] for 3-layer DPU composition
        //     (VIG0+VIG1 base, DMA1+DMA2 overlay MPO, DMA0 HW cursor; DMA3+DMA4 reserved for PianoDp).
        //   - default (piano-dpu-multilayer=0): publish MaxNumLayers=2 + IOMFBRGBSupportsCursorOnSCLregionKey=true
        //     so WindowServer detaches cursor onto its own swap layer while keeping single-plane desktop composition.
        // YUV detach stays explicitly disabled so 420v/packed video remains in CA's composed base.
        const bool wantThreeLayers = (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal && fFlipMode && fCursorMode &&
                                      fHwCursorMode && ((fLayerArg == 0 && fMultiLayerMode) || fLayerArg == 3));
        const bool wantTwoLayers = (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal && fFlipMode && fCursorMode &&
                                    ((fLayerArg == 0 && fHwCursorMode) || fLayerArg == 2));
        fMaxLayers = wantThreeLayers ? 3 : wantTwoLayers ? 2 : 1;
        if (!wantThreeLayers)
            fMultiLayerMode = false;
        if (!fExternal) {
            // Pipe 0: primary desktop; Pipe 1: overlay (3-layer) or cursor (2-layer); Pipe 2: cursor (3-layer).
            OSArray *pipeWidths = OSArray::withCapacity(4), *pipeHeights = OSArray::withCapacity(4);
            if (!pipeWidths || !pipeHeights) {
                OSSafeReleaseNULL(pipeWidths);
                OSSafeReleaseNULL(pipeHeights);
                break;
            }
            constexpr uint32_t kCursorMaxDim = 512u;
            for (unsigned i = 0; i < 4; ++i) {
                const uint32_t pw = i == 0 ? pianodpu::kRenderMaxWidth
                                  : (i == 1 && fMaxLayers == 3) ? width
                                  : (i == 1 && fMaxLayers == 2) ? kCursorMaxDim
                                  : (i == 2 && fMaxLayers == 3) ? kCursorMaxDim
                                                                : 0u;
                const uint32_t ph = i == 0 ? pianodpu::kRenderMaxHeight
                                  : (i == 1 && fMaxLayers == 3) ? height
                                  : (i == 1 && fMaxLayers == 2) ? kCursorMaxDim
                                  : (i == 2 && fMaxLayers == 3) ? kCursorMaxDim
                                                                : 0u;
                OSNumber *w = OSNumber::withNumber(pw, 32);
                OSNumber *h = OSNumber::withNumber(ph, 32);
                if (w) pipeWidths->setObject(w);
                if (h) pipeHeights->setObject(h);
                OSSafeReleaseNULL(w);
                OSSafeReleaseNULL(h);
            }
            const bool pipeLimits = pipeWidths->getCount() == 4 && pipeHeights->getCount() == 4 &&
                                    sourceLimits->setObject("MaxSrcRectWidthForPipe", pipeWidths) &&
                                    sourceLimits->setObject("MaxSrcRectHeightForPipe", pipeHeights);
            OSSafeReleaseNULL(pipeWidths);
            OSSafeReleaseNULL(pipeHeights);
            if (!pipeLimits)
                break;
        }
        const uint32_t scaleVal = goprefresh::scalingLimitValue(fHwScaleMode);
        if (scaleVal != 0 && !(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", scaleVal) &&
                               appendNumber(scalingLimits, "RGBLayer_MaxScale", scaleVal)))
            break;
        if (!fExternal)
            GOPLOG("IOMFBScalingLimits mode=%u (native-gop-hw-scale/display-hwscale: 0=omit, 1=4x, 2=1x-gpu-scale)\n",
                   static_cast<unsigned>(fHwScaleMode));
        if (!appendNumber(numLayers, "MaxNumLayers", fMaxLayers, 32) || !setProperty("IOMFBNumLayers", numLayers))
            break;
        // Publish ICC=false and no-HW-rotation/no-HW-flip (GopFramebuffer PR #33 ddd62f15)
        // unconditionally so SLSSetDisplayRotation rotates in software and keeps native panel timing;
        // advertise RGBMultiPlane strictly when 3-layer DPU MPO is enabled.
        if (!setProperty("IOMFBSupportsICC", kOSBooleanFalse) ||
            !setProperty("IOMFBSupportsRotation", kOSBooleanFalse) ||
            !setProperty("SupportsRotation", kOSBooleanFalse) ||
            !setProperty("IOMFBDisableFlip", kOSBooleanTrue) ||
            !setProperty("IOMFBRGBMultiPlaneSupportKey", fMaxLayers >= 3 ? kOSBooleanTrue : kOSBooleanFalse) ||
            !setProperty("IOMFBRGBSupportsCursorOnSCLregionKey", fMaxLayers >= 2 ? kOSBooleanTrue : kOSBooleanFalse) ||
            !setProperty("IOMFBYUVSupportKey", kOSBooleanFalse) ||
            !setProperty("IOMFBYUV420UnSupported", kOSBooleanTrue) ||
            !setProperty("IOMFBYUVPackedUnSupported", kOSBooleanTrue))
            break;
        setProperty("IOMFBUUID", fExternal ? pianodp::kFakeUuid : "4E474F50-4449-5350-0000-000000008750");
        // External, display index 0: the attributes macOS 27's WindowServer accepted on the VM-era display (UPSTREAM). D6's display:
        // external too, "primary" as piano-dp-fake-primary says (default 0, the panel's value; what WindowServer makes of it is D6's
        // question). native-gop-display-builtin=1: the panel built-in instead (fBuiltin).
        setProperty("external", !fBuiltin);
        setProperty("primary", fExternal ? static_cast<unsigned long long>(fFake.primary) : 0ULL, 32);
        done = setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) &&
            setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
            setProperty("IOMFBMaxSrcPixels", sourceLimits) &&
            (scaleVal ? setProperty("IOMFBScalingLimits", scalingLimits) : true);
    } while (false);
    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(whitePoint);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(sourceLimits);
    OSSafeReleaseNULL(scalingLimits);
    OSSafeReleaseNULL(numLayers);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    OSSafeReleaseNULL(colorHdr);
    if (!done || set_digital_out_mode(kColorID, fTimingID) != kIOReturnSuccess) {
        GOPLOG("createDisplayAttributes failed (%s)\n", done ? "set_digital_out_mode" : "an element or a property");
        return false;
    }
    GOPLOG("HDR pipeline: enabled=%u SupportsPQEOTF=%u SupportsBT2020RGB=%u (native-gop-display-hdr=%u)\n",
           unsigned(fHdrEnabled), unsigned(fHdrEnabled), unsigned(fHdrEnabled), unsigned(fHdrMode));
    GOPLOG("layer policy: IOMFBNumLayers MaxNumLayers=%u (32-bit); scl-cursor=%u; rgb-multiplane=%u; yuv-detach=0; gpuoom-plane1%s\n",
           unsigned(fMaxLayers), fMaxLayers >= 2 ? 1u : 0u, fMaxLayers >= 3 ? 1u : 0u,
           (fExplicitFalse && fMaxLayers == 1) ? "; explicit-false=1" : "");
    if (fBuiltin && fFlipMode && !setProperty("hardware-scale-api", uint64_t(kPianoDpuFlipVersion), 32))
        return false;
    return true;
}

// IOMobileFramebufferLegacy::get_timing_attributes_gated (27.3 slot 423): the refresh interval range. The family's own (kept with the
// contract off) fills 1/60 s whatever the mode and returns 1, which its callers (setDisplayRefreshProperties, dropDummySwaps_gated)
// test as true; this one fills fRefreshHz's period as both minimum and maximum (the panel's rate is fixed) and returns the same 1.
IOReturn NativeGopDisplay::get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *attributes, bool fixed) const
{
    if (!fRefreshContract)
        return IOMobileFramebufferLegacy::get_timing_attributes_gated(attributes, fixed);
    uint64_t *words = reinterpret_cast<uint64_t *>(attributes);
    auto toAbs = [](uint64_t ns) { uint64_t abs = 0; nanoseconds_to_absolutetime(ns, &abs); return abs; };
    const bool vrr = fVrrMinHz >= 24 && fVrrMinHz < fRefreshHz;
    if (!words || !(vrr ? goprefresh::vrrAttributes(fVrrMinHz, fRefreshHz, toAbs, words)
                        : goprefresh::fixedAttributes(fRefreshHz, toAbs, words)))
        return 0;
    if (++fTimingAttributeCalls <= 3) {
        if (vrr)
            GOPLOG("get_timing_attributes_gated(fixed %d): VRR %u..%u Hz, min %#llx, max %#llx, step %#llx\n", fixed,
                   fVrrMinHz, fRefreshHz, static_cast<unsigned long long>(words[goprefresh::kMinFixed]),
                   static_cast<unsigned long long>(words[goprefresh::kMaxFixed]),
                   static_cast<unsigned long long>(words[goprefresh::kStepFixed]));
        else
            GOPLOG("get_timing_attributes_gated(fixed %d): %u Hz, min = max %#llx\n", fixed, fRefreshHz,
                   static_cast<unsigned long long>(words[goprefresh::kMinFixed]));
    }
    return 1;
}

static_assert(static_cast<int32_t>(kIOReturnAborted) == static_cast<int32_t>(0xe00002ebu), "kIOReturnAborted drift");
static_assert(static_cast<int32_t>(kIOReturnUnsupported) == static_cast<int32_t>(0xe00002c7u), "kIOReturnUnsupported drift");
static_assert(static_cast<int32_t>(kIOReturnIOError) == static_cast<int32_t>(0xe00002cau), "kIOReturnIOError drift");

void NativeGopDisplay::setRefresh_gated(uint32_t hz, uint32_t timingID)
{
    const uint32_t prevHz = fRefreshHz;
    __atomic_store_n(&fRefreshHz, hz, __ATOMIC_RELEASE);
    __atomic_store_n(&fActiveRefreshHzAtomic, hz, __ATOMIC_RELEASE);
    fTimingID = timingID;
    const uint64_t periodNs = goprefresh::periodNs(hz);
    uint64_t periodAbs = 0;
    nanoseconds_to_absolutetime(periodNs, &periodAbs);
    // Reset pacing/period estimators so frame deadlines follow the new rate immediately
    // without locking onto the old cadence.
    __atomic_store_n(&fCalibratedPeriodAbs, 0ull, __ATOMIC_RELEASE);
    fLastVsyncNotifyAbs = 0;
    fPrevVblTs = 0;
    fVBLDue = 0;
    fVblIdleHysteresis.reset();
    if (fEarlyDone) {
        fEarlyDone->period = periodNs;
        fEarlyDone->resetTiming();
    }
    if (fPacing) {
        fPacing->periodTracker.reset();
        fPacing->relatch.cancel();
        const uint64_t halfPeriod = periodAbs / 2ull;
        fPacing->relatch.maxGuardAbs = halfPeriod > fPacing->relatch.baseGuardAbs ? halfPeriod : fPacing->relatch.baseGuardAbs;
    }
    if (fRelatchTimer)
        fRelatchTimer->cancelTimeout();
    // Invalidate color/gamma caches so any subsequent WindowServer color update re-applies cleanly
    // alongside PianoDpu's own PCC replay inside doModeSwitch().
    fColorSeen = 0;
    fGammaCached = false;
    // Bump mode generation so the copy thread skips cursorOnlyReuse and performs a full
    // base + QSEED geometry + UBWC4 + HW cursor re-commit on the next flip.
    __atomic_fetch_add(&fModeSwitchGen, 1u, __ATOMIC_RELEASE);
    if (!fExternal && fHwVsyncLive)
        dpuVsyncActivity();
    if (fVBL && !fVblStopped && !fVblIdle && !fHwVsyncLive) {
        if (fRefreshContract) {
            fVBLDue = goprefresh::nextDeadline(0, mach_absolute_time(), periodAbs);
            fVBL->cancelTimeout();
            fVBL->wakeAtTime(fVBLDue);
        } else if (hz) {
            fVBL->setTimeoutUS(1000000u / hz);
        }
    }
    GOPLOG("refresh switched: %u -> %u Hz (timingID %u, period %llu ns)\n",
           prevHz, hz, timingID, static_cast<unsigned long long>(periodNs));
}

namespace {
struct AsyncRefreshApplyArgs {
    uint32_t targetHz;
    uint32_t verifiedHz;
    IOReturn status;
    bool lockedOut;
};
}  // namespace

goppacing::AsyncRefreshState::EnqueueResult NativeGopDisplay::enqueueDynamicRefresh(uint32_t targetHz, bool *kicked)
{
    if (kicked)
        *kicked = false;
    if (fExternal || __atomic_load_n(&fDpuStopping, __ATOMIC_ACQUIRE))
        return goppacing::AsyncRefreshState::EnqueueResult::Stopping;
    if (!fDpuSwitchLock)
        return goppacing::AsyncRefreshState::EnqueueResult::Unsupported;
    bool didKick = false;
    IOLockLock(fDpuSwitchLock);
    if (__atomic_load_n(&fDpuStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(fDpuSwitchLock);
        return goppacing::AsyncRefreshState::EnqueueResult::Stopping;
    }
    if (!fDpuRefreshCall) {
        IOLockUnlock(fDpuSwitchLock);
        return goppacing::AsyncRefreshState::EnqueueResult::Unsupported;
    }
    bool shouldKick = false;
    const auto res = fAsyncRefresh.request(targetHz, shouldKick);
    if (shouldKick) {
        thread_call_enter(fDpuRefreshCall);
        didKick = true;
    }
    IOLockUnlock(fDpuSwitchLock);
    if (kicked)
        *kicked = didKick;
    return res;
}

IOReturn NativeGopDisplay::applyActiveRefreshGated(OSObject *owner, void *arg0, void *, void *, void *)
{
    auto *d = static_cast<NativeGopDisplay *>(owner);
    const auto *args = static_cast<const AsyncRefreshApplyArgs *>(arg0);
    if (!d || !args || __atomic_load_n(&d->fDpuStopping, __ATOMIC_ACQUIRE))
        return kIOReturnOffline;
    const uint32_t verifiedHz = args->verifiedHz;
    const bool ok = (args->status == kIOReturnSuccess && verifiedHz == args->targetHz);
    if (ok || goppacing::isDynamicVfpHz(verifiedHz, d->fAllow144Hz)) {
        const int idx = d->fModeTable.findHz(verifiedHz);
        const uint32_t newId = idx >= 0 ? d->fModeTable.timingId(static_cast<uint32_t>(idx), kTimingID) : d->fTimingID;
        d->setRefresh_gated(verifiedHz, newId);
        d->setProperty("DPTimingModeId", newId, 32);
        if (d->fRefreshContract)
            (void)iomfbSetDisplayRefreshProperties(d);
        if (d->fDpuNightShift)
            d->nightShiftCall("PianoDpuNightShiftModeSet");
        d->flushScanoutSwap(mach_absolute_time());
    }
    if (ok) {
        IOLog("NativeGopDisplay%s: dynamic refresh (async): switched to %u Hz (timing %u), IOMFBDisplayRefresh republished\n",
              d->logTag(), d->fRefreshHz, d->fTimingID);
        return kIOReturnSuccess;
    }
    if (args->lockedOut)
        d->fModeSwitchLocked = true;
    IOLog("NativeGopDisplay%s: dynamic refresh (async): switch to %u Hz failed (%#x), active %u Hz%s\n",
          d->logTag(), args->targetHz, args->status, d->fRefreshHz, d->fModeSwitchLocked ? " (locked)" : "");
    return args->status == kIOReturnSuccess ? kIOReturnIOError : args->status;
}

void NativeGopDisplay::dpuRefreshWorker(thread_call_param_t p0, thread_call_param_t)
{
    auto *d = static_cast<NativeGopDisplay *>(p0);
    if (!d || !d->fDpuSwitchLock)
        return;
    for (;;) {
        uint32_t targetHz = 0;
        IOLockLock(d->fDpuSwitchLock);
        const bool stopping = __atomic_load_n(&d->fDpuStopping, __ATOMIC_ACQUIRE);
        IOCommandGate *gate = (!stopping && d->fDpuGateRef && d->fAsyncRefresh.beginNext(targetHz)) ? d->fDpuGateRef : nullptr;
        if (gate)
            gate->retain();
        IOLockUnlock(d->fDpuSwitchLock);
        if (!gate)
            break;
        unsigned verifiedHz = 0;
        const IOReturn status = d->setPianoDpuMode(targetHz, verifiedHz);
        const bool lockedOut = (status != kIOReturnBusy && status != kIOReturnNotReady);
        AsyncRefreshApplyArgs args = {targetHz, verifiedHz, status, lockedOut};
        if (!__atomic_load_n(&d->fDpuStopping, __ATOMIC_ACQUIRE))
            gate->runAction(applyActiveRefreshGated, &args);
        gate->release();
        bool morePending = false;
        IOLockLock(d->fDpuSwitchLock);
        d->fAsyncRefresh.finishStep(verifiedHz, status == kIOReturnSuccess && verifiedHz == targetHz, lockedOut, morePending);
        IOLockUnlock(d->fDpuSwitchLock);
        if (!morePending || __atomic_load_n(&d->fDpuStopping, __ATOMIC_ACQUIRE))
            break;
    }
}

IOReturn NativeGopDisplay::publishMode_gated(unsigned int colorID, unsigned int timingID)
{
    const bool hdrActive = (colorID == kColorHdrID);
    if (fCopyLock) {
        IOLockLock(fCopyLock);
        fHdrColorActive = hdrActive;
        fRgb10Dirty = true;
        IOLockUnlock(fCopyLock);
    } else {
        fHdrColorActive = hdrActive;
        fRgb10Dirty = true;
    }
    at<uint32_t>(this, kDisplayWidth) = static_cast<uint32_t>(fVideo.v_width);
    at<uint32_t>(this, kDisplayHeight) = static_cast<uint32_t>(fVideo.v_height);
    setProperty("DisplayWidth", fVideo.v_width, 32);
    setProperty("DisplayHeight", fVideo.v_height, 32);
    if (!setProperty("DPTimingModeId", timingID, 32) && (fDpuModeHz || fModeTable.count > 1u))
        return kIOReturnNoResources;
    if (fDpuNightShift)
        nightShiftCall("PianoDpuNightShiftModeSet");
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::selectMode_gated(unsigned int colorID, unsigned int timingID)
{
    const int idx = fModeTable.findTimingId(timingID, kTimingID);
    if (idx < 0)
        return kIOReturnBadArgument;
    if (timingID != fTimingID)
        setRefresh_gated(fModeTable.hz[idx], timingID);
    const IOReturn result = publishMode_gated(colorID, timingID);
    if (fRefreshContract && !iomfbSetDisplayRefreshProperties(this))
        return kIOReturnNoResources;
    return result;
}

// The mode of a color and a timing element (the IDs published above); AppleParavirtDisplay's block takes the timing's active size.
// Real timing changes call "PianoDpuMode" outside the work-loop gate (matching erhai 801ee366) so swaps keep flowing while
// PianoDpu serializes MM0 bandwidth voting, porch latch verification, flip-epoch invalidation, and DpuPcc replay under ScopedFlipLock.
IOReturn NativeGopDisplay::set_digital_out_mode(unsigned int colorID, unsigned int timingID)
{
    if (colorID != kColorID && !(fHdrEnabled && colorID == kColorHdrID))
        return kIOReturnBadArgument;
    uint32_t targetHz = 0;
    const auto action = goprefresh::planModeSwitch(fModeTable, fTimingID, timingID, &targetHz, kTimingID);
    if (action == goprefresh::ModeSwitchAction::Invalid)
        return kIOReturnBadArgument;
    if (action == goprefresh::ModeSwitchAction::NoOp)
        return publishMode_gated(colorID, timingID);
    if (fDynRefresh && fDpuSwitchLock && fDpuRefreshCall && goppacing::isDynamicVfpHz(targetHz, fAllow144Hz)) {
        if (__atomic_load_n(&fDpuStopping, __ATOMIC_ACQUIRE))
            return kIOReturnNotReady;
        if (fModeSwitchLocked) {
            GOPLOG("dynamic refresh: request %u Hz ignored (locked at %u Hz after auto-revert)\n", targetHz, fRefreshHz);
            return kIOReturnAborted;
        }
        bool kicked = false;
        const auto res = enqueueDynamicRefresh(targetHz, &kicked);
        if (res == goppacing::AsyncRefreshState::EnqueueResult::Locked)
            return kIOReturnAborted;
        if (res == goppacing::AsyncRefreshState::EnqueueResult::Stopping)
            return kIOReturnNotReady;
        if (res == goppacing::AsyncRefreshState::EnqueueResult::InvalidRate ||
            res == goppacing::AsyncRefreshState::EnqueueResult::Unsupported)
            return kIOReturnUnsupported;
        GOPLOG("dynamic refresh: %s async switch %u -> %u Hz (timing %u, kicked=%u)\n",
               res == goppacing::AsyncRefreshState::EnqueueResult::Coalesced ? "coalesced" : "queued",
               fRefreshHz, targetHz, timingID, kicked ? 1u : 0u);
        fTimingID = timingID;
        __atomic_store_n(&fActiveRefreshHzAtomic, fRefreshHz, __ATOMIC_RELEASE);
        const IOReturn pub = publishMode_gated(colorID, timingID);
        flushScanoutSwap(mach_absolute_time());
        return pub;
    }
    unsigned verifiedHz = 0;
    const IOReturn status = setPianoDpuMode(targetHz, verifiedHz);
    const auto outcome = goprefresh::classifyModeSwitchReply(
        fModeTable, fRefreshHz, fTimingID, targetHz, timingID,
        static_cast<int32_t>(status), verifiedHz,
        static_cast<int32_t>(kIOReturnSuccess),
        static_cast<int32_t>(kIOReturnAborted),
        static_cast<int32_t>(kIOReturnUnsupported),
        static_cast<int32_t>(kIOReturnIOError),
        kTimingID);
    if (!outcome.commit) {
        if (outcome.syncActual) {
            struct SyncArgs {
                unsigned int colorID;
                unsigned int timingID;
            } args{colorID, outcome.finalTimingId};
            (void)getWorkLoop()->runAction([](OSObject *owner, void *p, void *, void *, void *) -> IOReturn {
                auto *a = static_cast<SyncArgs *>(p);
                return static_cast<NativeGopDisplay *>(owner)->selectMode_gated(a->colorID, a->timingID);
            }, this, &args);
        }
        GOPLOG("the panel stays at %u Hz, not %u (status=%#x verified=%u)\n",
               fRefreshHz, targetHz, status, verifiedHz);
        return static_cast<IOReturn>(outcome.returnCode);
    }
    struct SelectArgs {
        unsigned int colorID;
        unsigned int timingID;
    } args{colorID, timingID};
    return getWorkLoop()->runAction([](OSObject *owner, void *p, void *, void *, void *) -> IOReturn {
        auto *a = static_cast<SelectArgs *>(p);
        return static_cast<NativeGopDisplay *>(owner)->selectMode_gated(a->colorID, a->timingID);
    }, this, &args);
}

IOReturn NativeGopDisplay::get_block_size(task *, unsigned int block, unsigned int *bytes)
{
    if (block != goprefresh::kModeBlock)
        return kIOReturnUnsupported;
    if (!bytes)
        return kIOReturnBadArgument;
    *bytes = sizeof(goprefresh::ModeBlock);
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::get_block(task *, unsigned int block, unsigned int offset, unsigned long long const *, unsigned int,
                                     unsigned char *out, unsigned long bytes) const
{
    if (block != goprefresh::kModeBlock)
        return kIOReturnUnsupported;
    if (offset || !out || bytes != sizeof(goprefresh::ModeBlock))
        return kIOReturnBadArgument;
    const goprefresh::ModeBlock mode = {0, fHdrColorActive ? kColorHdrID : kColorID, fTimingID, {}};
    memcpy(out, &mode, sizeof mode);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay: dots per inch from the physical width (IOMobileFramebufferLegacy's reads "dot-pitch" of the AppleARMIODevice,
// which this provider is not), in integer arithmetic.
IOReturn NativeGopDisplay::get_dot_pitch(unsigned int *pitch)
{
    *pitch = gopdisplay::dotsPerInch(static_cast<uint32_t>(fVideo.v_width), fWidthMM);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay's hooks with nothing to do on a CPU-copied scanout: the swap and its layers need no mapping, there is no
// gamma or color hardware (the family's defaults are unsupported, AppleParavirtDisplay accepts them).
IOReturn NativeGopDisplay::verify_swap(IOMFBSwapIORequest *swap)   // AppleParavirtDisplay returns 1 (IOMobileFramebufferLegacy: 0)
{
    const uint8_t mask = swap ? (at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1u)) : 0u;
    if (mask != 0u) {
        if (!fExternal)
            dpuVsyncActivity();
        __atomic_fetch_add(&gGopDisplaySwaps, 1ull, __ATOMIC_RELAXED);
        if (auto *listener = __atomic_load_n(&gThermalListener, __ATOMIC_ACQUIRE))
            listener->callPlatformFunction(gThermalFrame, false, nullptr, nullptr, nullptr, nullptr);
    }
    if (!fSubmitted++)
        GOPLOG("first swap submitted\n");
    const uint32_t swapID = swap ? at<uint32_t>(swap, kSwapID) : 0u;
    auto recordVerifyReject = [&](gopcompose::VerifySwapRefusal reason, uint32_t detail) -> bool {
        ++fMultiLayerVerifyRefusals;
        return fPacing ? fPacing->verifySwapStats.noteReject(reason, swapID, detail)
                       : (fMultiLayerVerifyRefusals <= 8);
    };
#if NATIVE_GOP_IOMFB_ABI == 2
    // Fail-closed multi-layer eligibility gate (when piano-dpu-multilayer=1 / MaxNumLayers=3):
    // reject any overlay layer with rotation, non-default UI edge/soft-edge/EDR, UBWC4 compression,
    // scaling, unsupported format, out-of-bounds geometry, or <4px seam sliver back to WindowServer
    // GPU single-layer composition before committing hardware state.
    if (swap && fMaxLayers >= 3 && fMultiLayerMode && mask != 0u) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(swap);
        auto readWord = [bytes](size_t off) -> uint32_t {
            uint32_t v = 0;
            memcpy(&v, bytes + off, sizeof(v));
            return v;
        };
        gopcompose::SlotKind effKind[kSwapLayerCount] = {};
        for (unsigned l = 0; l < kSwapLayerCount; ++l) {
            if (mask >> l & 1u) {
                IOSurface *surf = at<IOSurface *>(swap, kSwapMainSurface + 8u * l);
                if (!surf) {
                    effKind[l] = gopcompose::SlotKind::none;
                    continue;
                }
                const uint64_t sw = ioSurfaceWidth(surf), sh = ioSurfaceHeight(surf);
                const bool small = sw > 0 && sh > 0 && sw <= 512 && sh <= 512;
                const IOSurfaceOriginAndExtents ext = small ? ioSurfaceOriginAndExtents(surf)
                                                            : IOSurfaceOriginAndExtents{};
                const bool curExt = small && gopcompose::hasValidCursorExtents(uint32_t(sw), uint32_t(sh), ext.words);
                effKind[l] = gopcompose::slotKindMultiLayer(l, ioSurfacePixelFormat(surf), sw, sh,
                                                            fVideo.v_width, fVideo.v_height, curExt);
                if (effKind[l] == gopcompose::SlotKind::other) {
                    if (recordVerifyReject(gopcompose::VerifySwapRefusal::SlotKindOther, ioSurfacePixelFormat(surf)))
                        GOPLOG("verify_swap rejected (unsupported/ambiguous layer %u %llux%llu fmt %#x curExt=%u): fallback to GPU\n",
                               l, sw, sh, ioSurfacePixelFormat(surf), unsigned(curExt));
                    return 0;
                }
            } else {
                effKind[l] = fLayerRoles.role(l);
            }
        }
        const gopcompose::MultiLayerSlots topo = gopcompose::pickMultiLayerSlots(effKind);
        if (!topo.zOrderValid) {
            const uint32_t detail = (topo.contentCount & 0xfu) | ((topo.cursorCount & 0xfu) << 4) |
                                    ((topo.otherCount & 0xfu) << 8);
            if (recordVerifyReject(gopcompose::VerifySwapRefusal::TopologyZOrder, detail))
                GOPLOG("verify_swap rejected (topology/z-order: content=%u cursor=%u other=%u base=%u ov=%u cur=%u): fallback to GPU\n",
                       topo.contentCount, topo.cursorCount, topo.otherCount,
                       topo.baseSlot, topo.overlaySlot, topo.cursorSlot);
            return 0;
        }
        if (topo.contentCount == 2u && __atomic_load_n(&fOverlayRuntimeDisabled, __ATOMIC_ACQUIRE)) {
            if (recordVerifyReject(gopcompose::VerifySwapRefusal::OverlayRuntimeOff, mask))
                GOPLOG("verify_swap rejected (overlay disabled at runtime by PianoDpu): fallback to GPU\n");
            return 0;
        }
        auto checkLayerAttrs = [&](unsigned slot, const char *label) -> bool {
            if (slot >= kSwapLayerCount || !(mask >> slot & 1u))
                return true;
            if (!at<IOSurface *>(swap, kSwapMainSurface + 8u * slot))
                return true;
            const uint32_t rot = readWord(kSwapLayerRotation + 4u * slot);
            const uint32_t edge = readWord(kSwapUiEdgeMode + 4u * slot);
            const uint32_t soft = readWord(kSwapUiSoftEdge + 4u * slot);
            const uint8_t edr = bytes[kSwapEdrCompBase + 9u * slot + 8u];
            const auto rej = gopcompose::validateLayerAttributes(rot, edge, soft, edr);
            if (rej != gopcompose::MultiLayerReject::none) {
                const uint32_t detail = (slot & 0xfu) | ((uint32_t(rej) & 0xffu) << 8) | ((rot & 0xfu) << 16);
                if (recordVerifyReject(gopcompose::VerifySwapRefusal::BaseOrCursorAttrs, detail))
                    GOPLOG("verify_swap rejected %s layer %u (reason=%u rot=%u edge=%u soft=%#x edr=%u): fallback to GPU\n",
                           label, slot, unsigned(rej), rot, edge, soft, unsigned(edr));
                return false;
            }
            return true;
        };
        const unsigned baseSlotIdx = topo.baseSlot;
        const unsigned overlaySlotIdx = topo.overlaySlot;
        const unsigned cursorSlotIdx = topo.cursorSlot;
        // Validate per-layer rotation/uiEdgeMode/uiSoftEdge/EDRComp on base & cursor whenever >1 layer is active.
        if (topo.contentCount >= 2u || (topo.contentCount >= 1u && topo.cursorCount >= 1u)) {
            if (!checkLayerAttrs(baseSlotIdx, "base") || !checkLayerAttrs(cursorSlotIdx, "cursor"))
                return 0;
        }
        // When an overlay is active (2 content layers), validate the base surface pixel format & layout
        // so HDR ('RGhA') / 10-bit ('b3a8'/'w30r'/'l10r'/'R10k') bases are rejected back to GPU composition
        // instead of falling through to CPU compose() which cannot render layer 2.
        if (topo.contentCount == 2u && baseSlotIdx < kSwapLayerCount) {
            IOSurface *baseSurf = nullptr;
            if (mask >> baseSlotIdx & 1u) {
                baseSurf = at<IOSurface *>(swap, kSwapMainSurface + 8u * baseSlotIdx);
            } else if (baseSlotIdx == fLayerRoles.baseSlot) {
                baseSurf = static_cast<IOSurface *>(const_cast<void *>(fPipe.layers.surface[0]));
            } else if (fPipe.layers.contentOverlayActive) {
                baseSurf = static_cast<IOSurface *>(const_cast<void *>(fPipe.layers.surface[2]));
            }
            if (!baseSurf) {
                if (recordVerifyReject(gopcompose::VerifySwapRefusal::UnknownRetainedBase, baseSlotIdx))
                    GOPLOG("verify_swap rejected (unknown retained base layer %u): fallback to GPU\n", baseSlotIdx);
                return 0;
            }
            const uint32_t bFmt = ioSurfacePixelFormat(baseSurf);
            const uint32_t bPlanes = ioSurfacePlaneCount(baseSurf);
            const bool bUbwc = hasGpuUbwcCompanion(baseSurf);
            const bool bUbwcAllowed = fFlipUbwc && __atomic_load_n(&gOpd2404DpuUbwcScanout, __ATOMIC_ACQUIRE) > 0;
            const gopcompose::CursorLayout bLin = gopcompose::cursorLayout(
                bFmt, bPlanes, ioSurfaceBaseOffset(baseSurf), ioSurfaceBytesPerRow(baseSurf),
                bPlanes == 1 ? ioSurfacePlaneOffset(baseSurf, 0) : 0,
                bPlanes == 1 ? ioSurfacePlaneBytesPerRow(baseSurf, 0) : 0,
                bPlanes == 1 ? ioSurfacePlaneBytesPerElement(baseSurf, 0) : 0);
            const auto baseRej = gopcompose::validateMultiLayerBase(bFmt, bPlanes, bUbwc, bUbwcAllowed, bLin.ok);
            if (baseRej != gopcompose::MultiLayerReject::none) {
                if (recordVerifyReject(gopcompose::VerifySwapRefusal::BaseFormatLayout, bFmt))
                    GOPLOG("verify_swap rejected base layer %u (reason=%u fmt=%#x planes=%u ubwc=%u): fallback to GPU\n",
                           baseSlotIdx, unsigned(baseRej), bFmt, bPlanes, unsigned(bUbwc));
                return 0;
            }
        }
        if (overlaySlotIdx < kSwapLayerCount && (mask >> overlaySlotIdx & 1u)) {
            IOSurface *ov = at<IOSurface *>(swap, kSwapMainSurface + 8u * overlaySlotIdx);
            IOMemoryDescriptor *ovMem = ov ? ioSurfaceMemory(ov) : nullptr;
            const uint32_t ovFmt = ov ? ioSurfacePixelFormat(ov) : 0u;
            const uint32_t ovPlanes = ov ? ioSurfacePlaneCount(ov) : 0u;
            const gopcompose::CursorLayout cl = ov ? gopcompose::cursorLayout(
                ovFmt, ovPlanes, ioSurfaceBaseOffset(ov), ioSurfaceBytesPerRow(ov),
                ovPlanes == 1 ? ioSurfacePlaneOffset(ov, 0) : 0,
                ovPlanes == 1 ? ioSurfacePlaneBytesPerRow(ov, 0) : 0,
                ovPlanes == 1 ? ioSurfacePlaneBytesPerElement(ov, 0) : 0) : gopcompose::CursorLayout{};
            gopcompose::OverlaySwapCheck chk{};
            chk.format = cl.ok ? cl.format : ovFmt;
            chk.planes = cl.ok ? 1u : ovPlanes;
            chk.width = ov ? ioSurfaceWidth(ov) : 0;
            chk.height = ov ? ioSurfaceHeight(ov) : 0;
            chk.offset = cl.ok ? cl.offset : (ov ? ioSurfaceBaseOffset(ov) : 0);
            chk.rowBytes = cl.ok ? cl.rowBytes : (ov ? ioSurfaceBytesPerRow(ov) : 0);
            chk.allocBytes = ovMem ? static_cast<uint64_t>(ovMem->getLength()) : 0;
            chk.ubwcCompressed = ov && hasGpuUbwcCompanion(ov);
            memcpy(&chk.src, bytes + kSwapLayerSourceRect + 16u * overlaySlotIdx, sizeof(chk.src));
            memcpy(&chk.dst, bytes + kSwapLayerDestRect + 16u * overlaySlotIdx, sizeof(chk.dst));
            chk.rotation = readWord(kSwapLayerRotation + 4u * overlaySlotIdx);
            chk.uiEdgeMode = readWord(kSwapUiEdgeMode + 4u * overlaySlotIdx);
            chk.uiSoftEdgeBits = readWord(kSwapUiSoftEdge + 4u * overlaySlotIdx);
            chk.edrCompEnable = bytes[kSwapEdrCompBase + 9u * overlaySlotIdx + 8u];
            const auto rej = gopcompose::validateOverlayLayer(
                chk, static_cast<uint32_t>(fVideo.v_width), static_cast<uint32_t>(fVideo.v_height));
            if (rej != gopcompose::MultiLayerReject::none) {
                const auto reason = gopcompose::classifyOverlayReject(rej);
                const uint32_t detail = (uint32_t(rej) & 0xffu) | ((chk.ubwcCompressed ? 1u : 0u) << 8) |
                                        ((chk.rotation & 0xfu) << 12) | ((chk.uiEdgeMode & 0xfu) << 16);
                if (recordVerifyReject(reason, detail))
                    GOPLOG("verify_swap rejected overlay layer %u (reason=%u/%s fmt=%#x ubwc=%u rot=%u edge=%u): fallback to GPU\n",
                           overlaySlotIdx, unsigned(rej), gopcompose::verifySwapRefusalName(reason),
                           ovFmt, unsigned(chk.ubwcCompressed), chk.rotation, chk.uiEdgeMode);
                return 0;
            }
        }
    }
#endif
    (void)recordVerifyReject;
    if (fPacing)
        fPacing->verifySwapStats.noteAccept();
    return 1;
}
IOReturn NativeGopDisplay::swap_layer_map(IOMFBSwapIORequest *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::set_display_device(unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::get_gamma_table(IOMFBGammaTable *) {return kIOReturnUnsupported;}

static_assert(static_cast<int32_t>(kIOReturnNotReady) == static_cast<int32_t>(0xe00002d8u), "kIOReturnNotReady drift");
static_assert(static_cast<int32_t>(kIOReturnBusy) == static_cast<int32_t>(0xe00002d5u), "kIOReturnBusy drift");
static_assert(static_cast<int32_t>(kIOReturnOffline) == static_cast<int32_t>(0xe00002d7u), "kIOReturnOffline drift");

// Success only when the DPU applied the table (piano-dpu-pcc=2 fits ramps that are scaled copies of each other to a PCC diagonal);
// otherwise propagate the DPU status or kIOReturnUnsupported, the family's own answer.
// Transient failures (missing DPU, NotReady/Busy/Offline) are NOT cached so early-boot calls retry cleanly.
IOReturn NativeGopDisplay::set_gamma_table(IOMFBGammaTable *table)
{
    if (!table)
        return kIOReturnBadArgument;
    if (!fDpuPcc)
        return kIOReturnUnsupported;
    const uint32_t *w = reinterpret_cast<const uint32_t *>(table);
    const unsigned words = fDpuPcc >= 2 ? kGammaWords : 16;
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < words; i++)
        hash = (hash ^ w[i]) * 16777619u;
    fGammaCalls++;
    if (!fDpuNightShift && fGammaCached && hash == fGammaHash)
        return fGammaResult;
    IOService *dpu = dpuService(true);
    const IOReturn status = dpu ? dpu->callPlatformFunction("PianoDpuGammaTable", false, const_cast<uint32_t *>(w),
                                                            reinterpret_cast<void *>(uintptr_t(fDpuPcc >= 2 ? kGammaWords : 0)), nullptr, nullptr)
                                : kIOReturnNotReady;
    if (!dpu || gopcolor::isTransientPccError(status)) {
        fGammaCached = false;
    } else {
        fGammaCached = true;
        fGammaHash = hash;
        fGammaResult = status;
    }
    if (++fGammaChanges <= 8 || fGammaChanges % 100 == 0)
        GOPLOG("set_gamma_table #%u (call %u): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x%s status=%#x\n",
              fGammaChanges, fGammaCalls, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14],
              w[15], fDpuPcc >= 2 ? " (771 words handed over)" : "", status);
    return status;
}
IOReturn NativeGopDisplay::set_color_remap_mode(DisplayColorRemapMode mode)
{
    fColorRemapMode = mode;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::get_color_remap_mode(DisplayColorRemapMode *mode) const
{
    *mode = fColorRemapMode;
    return kIOReturnSuccess;
}
// Each new matrix of a function handed to PianoDpu's PCC (a 3x3 matrix, no constant term); the same matrix again is only counted.
// Without a PCC owner, an identity transform (zero offsets and S31.32 identity 3x3, or null) is already a no-op in hardware and
// succeeds so WindowServer does not retry every frame; any non-identity matrix or non-zero 27.3 ABI-2 offset returns kIOReturnUnsupported.
// Transient failures (missing DPU, NotReady/Busy/Offline) are NOT cached so early-boot calls retry cleanly.
IOReturn NativeGopDisplay::swap_set_color_matrix(IOMFBColorFixedMatrix *matrix, IOMFBColorMatrixFunction function, unsigned int arg)
{
    uint64_t raw[9];
    const uint32_t f = static_cast<uint32_t>(function);
    switch (gopcolor::planSwapColorMatrix(matrix, NATIVE_GOP_IOMFB_ABI == 2, fDpuPcc != 0, f, arg, raw)) {
    case gopcolor::SwapColorMatrixAction::unsupported:
        return kIOReturnUnsupported;
    case gopcolor::SwapColorMatrixAction::noopIdentity:
        return kIOReturnSuccess;
    case gopcolor::SwapColorMatrixAction::forwardToPcc:
        break;
    }
    const uint32_t slot = f % kColorFunctions;
    fColorCalls++;
    if ((fColorSeen >> slot & 1) && fColorFunction[slot] == f && !memcmp(fColorLast[slot], raw, sizeof(raw)))
        return fColorResult[slot];
    IOService *dpu = dpuService(true);
    const IOReturn status = dpu ? dpu->callPlatformFunction("PianoDpuColorMatrix", false, raw, reinterpret_cast<void *>(uintptr_t(f)),
                                                            reinterpret_cast<void *>(uintptr_t(arg)), nullptr)
                                : kIOReturnNotReady;
    if (!dpu || gopcolor::isTransientPccError(status)) {
        fColorSeen &= ~(1u << slot);
    } else {
        fColorSeen |= 1u << slot;
        fColorFunction[slot] = f;
        memcpy(fColorLast[slot], raw, sizeof(raw));
        fColorResult[slot] = status;
    }
    if (++fColorChanges <= 16 || fColorChanges % 100 == 0)
        GOPLOG("swap_set_color_matrix #%u (call %u): function %u arg %#x: %016llx %016llx %016llx | %016llx %016llx %016llx | "
              "%016llx %016llx %016llx status=%#x\n", fColorChanges, fColorCalls, f, arg, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
              raw[8], status);
    return status;
}

IOReturn NativeGopDisplay::nightShiftCall(const char *name, void *value)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction(name, false, value, nullptr, nullptr, nullptr) : kIOReturnNotReady;
}

// Each callback is forwarded when M4 is enabled. Deduplication here rate-limits the observer only.
IOReturn NativeGopDisplay::set_matrix(unsigned int location, unsigned long long const (*matrix)[3][3])
{
    // Without the color log, succeed cleanly (matching S8E) so WindowServer does not retry and spam
    // "Failed to set ICC matrix" / "IOMFB was not able to set accessibility matrix" on every swap.
    if (!fColorLog)
        return kIOReturnSuccess;
    if (!matrix)
        return fDpuNightShift ? kIOReturnBadArgument : kIOReturnSuccess;
    uint64_t m[9];
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 3; ++c)
            m[3 * r + c] = (*matrix)[r][c];
    const uint32_t hash = gopcolor::matrixHash(location, m);
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fMatrixCalls;
    const bool changed = !fMatrixChanges || hash != fMatrixHash;
    if (changed) {
        fMatrixHash = hash;
        ++fMatrixChanges;
    }
    const uint32_t changes = fMatrixChanges;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift && location == gopcolor::kNightShiftLocation
        ? nightShiftCall("PianoDpuNightShiftMatrix", m) : kIOReturnSuccess;
    if (changed && gopcolor::logged(changes)) {
        long long k[9];
        for (unsigned i = 0; i < 9; ++i)
            k[i] = static_cast<long long>(gopcolor::s3132ToMilli(m[i]));
        GOPLOG("set_matrix #%u (call %u): location %u, %s [%lld %lld %lld | %lld %lld %lld | %lld %lld %lld] (thousandths, [out][in]); "
               "raw %016llx %016llx %016llx | %016llx %016llx %016llx | %016llx %016llx %016llx; result %#x\n",
               changes, calls, location, gopcolor::shapeName(gopcolor::shape(m)), k[0], k[1], k[2], k[3], k[4], k[5], k[6],
               k[7], k[8], m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], result);
    }
    return result;
}
IOReturn NativeGopDisplay::setBrightnessCorrection(unsigned int value)
{
    if (!fColorLog)
        return kIOReturnSuccess;
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fCorrectionCalls;
    const bool changed = !fCorrectionChanges || value != fCorrectionLast;
    if (changed) {
        fCorrectionLast = value;
        ++fCorrectionChanges;
    }
    const uint32_t changes = fCorrectionChanges, matrixCalls = fMatrixCalls;
    IOLockUnlock(fCopyLock);
    // native-gop-display-night-shift-corr=0 (default): hardware backlight already carries brightness, so do not
    // forward brightness gain to DPU PCC unless explicitly enabled (avoids double-dimming).
    const IOReturn result = (fDpuNightShift && fNightShiftCorr)
                                ? nightShiftCall("PianoDpuNightShiftCorrection", reinterpret_cast<void *>(uintptr_t(value)))
                                : kIOReturnSuccess;
    if (changed && gopcolor::logged(changes))
        GOPLOG("setBrightnessCorrection #%u (call %u): %#x (%u thousandths, 16.16), matrix calls %u; result %#x\n", changes,
               calls, value, gopcolor::u1616ToMilli(value), matrixCalls, result);
    return result;
}

// The slots IOMobileFramebufferLegacy leaves pure, as AppleParavirtDisplay implements them.
IOReturn NativeGopDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType type, IOMFBNotifyRequest *request, unsigned int mask)
{
    if (type != 3)
        return kIOReturnBadArgument;
    at<uint32_t>(request, kNotifyMask) = mask;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::supported_frame_info(unsigned int index, unsigned int *count, char (*key)[64], unsigned int *mask)
{
    if (!fFrameInfoEnabled) {
        if (count) *count = 0;
        return kIOReturnUnsupported;
    }
    if (!count || !key || !mask)
        return kIOReturnBadArgument;
    return gopframeinfo::supported(index, count, key, mask) ? kIOReturnSuccess : kIOReturnBadArgument;
}
// The family's add_notification_gated skips setAsyncReference64 when slot 461 returns true; type-3 notifications
// here still go through do_swap_info_notify_gated's classic OSAsyncReference64 transport.
bool NativeGopDisplay::finfo_support_io_shared_queue() {return false;}
IOReturn NativeGopDisplay::factory_portal(void *, task *) {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::executeFactoryConfigurations_gated() {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) {return kIOReturnSuccess;}

// AppleParavirtDisplay::notify_swap_done_gated: the family calls it as the current swap completes; the swap info goes to the
// clients (swap_info_notify_dispatch_gated, which calls do_swap_info_notify_gated per request) unless notifications are held.
IOReturn NativeGopDisplay::notify_swap_done_gated(unsigned int swapID, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
    finishSwap(swapID);
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const bool dropped = !swap || at<uint32_t>(swap, kSwapDropReasons) != 0;
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t nowCont = mach_continuous_time();
    const uint64_t pendingLatch = fPendingRelbufAbs;
    const bool deferRelbuf = !fExternal && __atomic_load_n(&fDeferRelbuf, __ATOMIC_ACQUIRE) != 0;
    const bool flipLatched = fPendingFlipLatched;
    const bool bootBacked = fPendingBootBack;
    fPendingRelbufAbs = 0;
    fPendingFlipLatched = false;
    fPendingBootBack = false;
    if (dropped) {
        __atomic_store_n(&fPendingShownMeta, 0ull, __ATOMIC_RELEASE);
#if NATIVE_GOP_IOMFB_ABI == 2
        if (!fExternal && swapID) {
            const gopswap::RelbufAction act =
                gopswap::planRelbufDispatch(deferRelbuf, false, bootBacked, true, swapID, fScanoutSwapID);
            if (act.releasePrevSwapID) {
                const uint64_t t = pendingLatch ? pendingLatch : nowAbs;
                (void)iomfbRelbufInfoDispatch(this, act.releasePrevSwapID, t, t);
            }
        }
#else
        (void)deferRelbuf;
        (void)flipLatched;
        (void)bootBacked;
#endif
        return kIOReturnUnsupported;
    }
    const uint64_t familyTime = at<uint64_t>(this, kSwapInfoTime);
    uint64_t reportTimeAbs = familyTime ? familyTime : nowAbs;
    if (!fExternal && fPacing) {
        const auto res = fPacing->presentFeedback.resolve(
            pendingLatch, __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE), familyTime, nowAbs, effectivePeriodAbs(), fHwVsyncLive);
        reportTimeAbs = res.timestampAbs;
        at<uint64_t>(this, kSwapInfoTime) = reportTimeAbs;
        if (pendingLatch) {
            const uint64_t shownMeta = __atomic_exchange_n(&fPendingShownMeta, 0ull, __ATOMIC_ACQ_REL);
            if (shownMeta && erhaiTraceOn(fTrace)) {
                uint32_t shownDeltaUs = 0x80000000u;
                if (reportTimeAbs) {
                    const bool neg = reportTimeAbs < pendingLatch;
                    uint64_t diffNs = 0;
                    absolutetime_to_nanoseconds(neg ? (pendingLatch - reportTimeAbs) : (reportTimeAbs - pendingLatch), &diffNs);
                    const uint64_t diffUs = diffNs / 1000ull;
                    const uint64_t clamped = diffUs > 0x7fffffffull ? 0x7fffffffull : diffUs;
                    shownDeltaUs = neg ? static_cast<uint32_t>(-static_cast<int32_t>(clamped))
                                       : static_cast<uint32_t>(clamped);
                }
                erhaiTraceSlow(fTrace, kErhaiTraceShown, uint32_t(shownMeta >> 2), uint32_t((shownMeta >> 1) & 1u), shownDeltaUs);
            }
        }
#if NATIVE_GOP_IOMFB_ABI == 2
        if (swapID) {
            const gopswap::RelbufAction act =
                gopswap::planRelbufDispatch(deferRelbuf, flipLatched, bootBacked, false, swapID, fScanoutSwapID);
            if (act.releasePrevSwapID)
                (void)iomfbRelbufInfoDispatch(this, act.releasePrevSwapID, reportTimeAbs, reportTimeAbs);
            if (act.releaseCurrentSwap)
                (void)iomfbRelbufInfoDispatch(this, swapID, reportTimeAbs, reportTimeAbs);
        }
#endif
    }
    // SwapInfo::words[0] (Presentation_time) must be in mach_continuous_time (matching Requested_presentation in words[2])
    // because IOMobileFramebuffer.framework _kern_egest_timestamp converts both cont -> abs; passing raw mach_absolute_time
    // poisons CoreAnimation pacing after the first sleep/wake cycle (nowCont > nowAbs).
    const uint64_t reportTimeCont = gopswap::absToContinuous(reportTimeAbs, nowAbs, nowCont);
    SwapInfo *info = &fSwapInfo[fSwapInfoWrite];
    *info = {swapID, {reportTimeCont, 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
    if (swapInfoHeld(this)) {
        fSwapInfoWrite = (fSwapInfoWrite + 1) % kSwapInfoRing;
        return kIOReturnSuccess;
    }
    for (; fSwapInfoRead != fSwapInfoWrite; fSwapInfoRead = (fSwapInfoRead + 1) % kSwapInfoRing)
        iomfbSwapInfoDispatch(this, &fSwapInfo[fSwapInfoRead]);
    iomfbSwapInfoDispatch(this, info);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay::do_swap_info_notify_gated: the request's async result is the mask, the swap ID and the words it asks for.
IOReturn NativeGopDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest *request, const SwapInfoBlob *blob)
{
    const SwapInfo *info = reinterpret_cast<const SwapInfo *>(blob);
    uint32_t mask = at<uint32_t>(request, kNotifyMask);
    io_user_reference_t args[12] = {mask, info->swapID};
    unsigned count = 2;
    for (unsigned word = 0; word < 5; word++) {
        if (!(mask >> word & 1))
            continue;
        const uint64_t last = at<uint64_t>(request, kNotifyLastTime);
        uint64_t value = word == 1 ? (last && info->words[0] >= last ? info->words[0] - last : 0) : info->words[word];
        unsigned need = mask >> 31 ? 2 : 1;
        if (count + need > 12) {
            IOLog("IOMFB Packer put: ran out of space\n");
            continue;
        }
        if (need == 2) {
            args[count++] = static_cast<uint32_t>(value);
            args[count++] = value >> 32;
        } else {
            args[count++] = value;
        }
    }
    at<uint64_t>(request, kNotifyLastTime) = info->words[0];
    return userClientSendAsyncResult(&at<io_user_reference_t>(request, kNotifyAsyncReference), kIOReturnSuccess, args, count,
                                     kIOUserNotifyOptionCanDrop);
}
IOReturn NativeGopDisplay::notify_crc_ready_gated(unsigned int) {return kIOReturnSuccess;}
bool NativeGopDisplay::are_timings_enabled() const {return false;}
uint32_t NativeGopDisplay::protection_bits() {return gopcompose::kProtectionBits;}

// UniXNU-piano (2026-11-11): the display's nub, here so the native collection needs no other display kext. IOMobileFramebuffer.framework
// counts the DisplayPortCount of the AppleParavirtGPU services (it matches the class name) when an /arm-io node is compatible
// "paravirtualizedgraphics,gpu" (make-piano-adt.py's /arm-io/gop-display). One display port, as the VM-era nub (UPSTREAM); two with
// D6's arguments.
class AppleParavirtGPU : public IOService {
    OSDeclareDefaultStructors(AppleParavirtGPU)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleParavirtGPU, IOService)

bool AppleParavirtGPU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    // D6 (piano-dp-fake, DpFake.h): a second display port for NativeGopDisplay's second instance, so WindowServer waits for both.
    const bool fake = fakeFromBootArgs().armed;
    setProperty("DisplayPortCount", fake ? 2ULL : 1ULL, 32);
    registerService();
    IOLog("NativeGopDisplay: AppleParavirtGPU nub on %s, %s\n", provider->getName(),
          fake ? "2 display ports (piano-dp-fake: the second is D6's RAM-backed test display)" : "1 display port");
    return true;
}
