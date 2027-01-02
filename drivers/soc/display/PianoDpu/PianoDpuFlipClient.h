// SPDX-License-Identifier: BSD-2-Clause-Patent
// The PianoDpu service's flip interface (B1b), header only: no link dependency. The caller finds the
// service by its class name (IOService::serviceMatching("PianoDpu"), registered only with piano-dpu=2; flips served with piano-dpu=2) and calls
//   service->callPlatformFunction("PianoDpuFlip", false, request, handoff, nullptr, nullptr)
// with a PianoDpuFlipRequest. It returns kIOReturnSuccess when the request was understood; the outcome is request->result:
//   surface != nullptr   scan that IOSurface out directly: its pages are mapped into an IOVA window of the DPU's SMMU bank (once per
//                        surface), the CPU caches over the rows the DPU fetches are cleaned, the pipes that scan the boot framebuffer
//                        are pointed at it with one CTL flush, and the call returns once the hardware latched it (at the next frame,
//                        < 8.4 ms at 120 Hz; at most piano-dpu-latch ms). kPianoDpuFlipShown: on the panel now, the previous surface
//                        free. kPianoDpuFlipPaused asks the caller to keep the frame queued for wake. Other refusals use the boot
//                        framebuffer fallback (the caller copies the frame there and asks for it back with surface = nullptr).
//   surface == nullptr   back to the boot framebuffer (the caller has just copied a frame there): returns once latched, at once when it
//                        is on the panel already. kPianoDpuFlipShown.
// A failure on the hardware side (an SMMU fault, a missed latch, an underrun) puts the boot framebuffer back on the panel and the
// translation back as found, and every later request is refused (kPianoDpuFlipOff): the copy for the rest of the boot.
// Blocking (a latch wait): call it from a thread, never with a command gate or a spinlock held, never from an interrupt.
// NativeGopDisplay calls it from its copy thread, after the GPU's fence wait (native-gop-display-flip=1).
#ifndef PIANO_DPU_FLIP_CLIENT_H
#define PIANO_DPU_FLIP_CLIENT_H
#include <stddef.h>
#include <stdint.h>

#define kPianoDpuServiceClass "PianoDpu"
#define kPianoDpuFlipFunction "PianoDpuFlip"
#define kPianoDpuCabcFunction "PianoDpuCabc"
#define kPianoDpuTouchFunction "PianoDpuTouch"
#define kPianoDpuCursorFunction "PianoDpuCursor"
#define kPianoDpuFlipVersion 6u

constexpr uint32_t kPianoDpuFlipFlagUbwc4 = 1u << 0;         // scanout is 2-plane UBWC 4.0 'BGRA' (metaOffset/metaRowBytes valid)
constexpr uint32_t kPianoDpuFlipFlagCursorPresent = 1u << 1; // stage HW cursor pipe alongside base frame (cursor* fields valid)
constexpr uint32_t kPianoDpuFlipFlagCursorOnlyReuse = 1u << 2; // cursor-only update reuses the base currently held by NativeGopDisplay
constexpr uint32_t kPianoDpuFlipFlagOverlayPresent = 1u << 3; // stage HW overlay pipe(s) between base and cursor (overlay* fields valid)
constexpr uint32_t kPianoDpuFlipFlagOverlayUbwc4 = 1u << 4;   // overlay is 2-plane UBWC 4.0 'BGRA' (rejected fail-closed on DMA-only overlay pipes)
constexpr uint32_t kPianoDpuFlipFlagOverlayOpaque = 1u << 5;  // overlay uses opaque replace (0x400) instead of premul alpha (0x600)
constexpr uint32_t kPianoDpuFlipFlagOverlayStraightAlpha = 1u << 6; // overlay uses coverage/straight alpha (0x602)

constexpr uint32_t kPianoDpuFlipOutCursorShown = 1u << 0;        // HW cursor pipe is staged and latched on panel
constexpr uint32_t kPianoDpuFlipOutTransientUnderrun = 1u << 1;  // latched with a cleared transient non-cursor underrun
constexpr uint32_t kPianoDpuFlipOutOverlayShown = 1u << 2;       // HW overlay pipe(s) are staged and latched on panel

// Hardware vsync subscription and vblank keep-alive for NativeGopDisplay. Non-blocking; safe to call from the
// work loop or swap path while a flip waits. Callback runs in primary interrupt context with PianoDpu's IRQ lock held.
#define kPianoDpuVsyncFunction "PianoDpuVsync"
#define kPianoDpuVsyncVersion 1u
// Linux drm_vblank.c drm_vblank_offdelay: keep INTF1 vsync IRQ on this long after last activity.
constexpr uint32_t kPianoDpuVsyncOffDelayMs = 5000;
constexpr uint32_t kPianoDpuVsyncDefaultIdleFrames = 600;  // 5000 ms at 120 Hz (DRM vblank off delay)

enum PianoDpuVsyncOp : uint32_t {
  kPianoDpuVsyncRegister = 0,   // set/clear primary-IRQ callback and query state
  kPianoDpuVsyncActivity = 1,   // mark display active: keep INTF1 vsync IRQ on for idleFrames (0 -> default)
  kPianoDpuVsyncDisable = 2,    // clear keep-alive (e.g. display off or teardown)
  kPianoDpuVsyncQuery = 3,      // read latest (timestampAbs, seq, irqLive, active) without mutating state
};

typedef void (*PianoDpuVsyncCallback)(void *context, uint64_t timestampAbs, uint64_t seq);

struct PianoDpuVsyncRequest {
  uint32_t size;                // sizeof(PianoDpuVsyncRequest)
  uint32_t version;             // kPianoDpuVsyncVersion
  uint32_t op;                  // PianoDpuVsyncOp
  uint32_t idleFrames;          // for Activity (0 -> kPianoDpuVsyncDefaultIdleFrames)
  PianoDpuVsyncCallback callback;
  void *context;
  // out
  uint64_t timestampAbs;        // latest hardware vsync mach_absolute_time() (0 if none yet)
  uint64_t seq;                 // monotonic hardware vsync sequence number
  uint32_t irqLive;             // 1 if PianoDpu is serving, not paused, and SPI 83 vsync IRQ is live
  uint32_t active;              // 1 if INTF1 vsync IRQ is currently enabled
};

// Kernel-only readout for NativeGopDisplay. The callback runs outside the flip lock while the window's
// surface, wiring and CPU map are held. A null surface selects the boot framebuffer. changed is set
// when the scanout changed during the callback; the copied frame is kept.
#define kPianoDpuScanoutFunction "PianoDpuScanout"
class OSObject;
class IOMemoryMap;
struct PianoDpuScanoutRequest {
  int (*read)(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride,
              uint32_t width, uint32_t height);
  void *context;
  int error;                  // callback result
  bool changed;               // scanout changed while reading (caller keeps the frame)
};
// Optional second argument to PianoDpuScanout for the boot-gated snapshot diagnostic.
// A sample is available only when the corresponding try-lock succeeded.
enum class PianoDpuScanoutBusy : uint8_t { none, initialLock, finalLock, changed };
struct PianoDpuScanoutSample {
  bool available = false;
  bool surface = false;
  uint32_t base = 0, stride = 0, state = 0;
  uint64_t flips = 0, reshows = 0, toBoot = 0;
};
struct PianoDpuScanoutDiagnostics {
  PianoDpuScanoutBusy busy = PianoDpuScanoutBusy::none;
  PianoDpuScanoutSample before, after;
};
// Optional pointer-sized value in handoff. Legacy callers pass nullptr. Only pass this at a producer handoff with known completion.
constexpr uintptr_t kPianoDpuFlipProducerComplete = 1;

enum PianoDpuFlipResult : uint32_t {
  kPianoDpuFlipShown = 0,     // latched: on the panel
  kPianoDpuFlipOff,              // service not serving: piano-dpu-flip below 4, not ready yet, or off for the boot after a failure
  kPianoDpuFlipFormat,        // not 'BGRA' (8-bit): 'RGhA' half float, 'b3a8' and the rest are copied
  kPianoDpuFlipPlanes,        // a planar surface
  kPianoDpuFlipSize,          // source ROI or backing does not fit the guarded SMMU window
  kPianoDpuFlipStride,        // row bytes above 0xffff, below the surface's pixel width, or not a multiple of 64
  kPianoDpuFlipAlign,         // the pixels' offset in the memory is not a multiple of 64
  kPianoDpuFlipMemory,        // the memory could not be prepared, listed (4 KiB pages inside XNU's RAM) or mapped
  kPianoDpuFlipSlots,         // no window free (all are on screen or pending)
  kPianoDpuFlipClean,         // required pixel clean failed
  kPianoDpuFlipLatch,         // the hardware did not latch in time: that frame refused only (recovers via settle())
  kPianoDpuFlipFault,         // an SMMU fault: reverted, off for the boot
  kPianoDpuFlipUnderrun,      // an underrun: reverted, off for the boot
  kPianoDpuFlipVersionMismatch,
  kPianoDpuFlipPaused,        // panel asleep or unsafe: keep the request and retry after wake
  kPianoDpuFlipUbwc,             // UBWC decode error reported by DPU: reverted, off for the boot
  kPianoDpuFlipCursorOff,        // HW cursor disabled or no spare cursor pipes (service stays ready; base UBWC unaffected)
  kPianoDpuFlipCursorTransient,  // single-frame cursor missed latch or non-fatal underrun (frame rejected; service stays ready)
  kPianoDpuFlipUbwcTransient,    // single-frame UBWC decode error (cleared & rejected; previous safe frame kept; service stays ready)
  kPianoDpuFlipOverlayOff,       // HW overlay disabled, no spare overlay pipes, or unsupported overlay config (non-fatal; base UBWC unaffected)
  kPianoDpuFlipResults
};

struct PianoDpuFlipRequest {
  uint32_t size;              // sizeof(PianoDpuFlipRequest)
  uint32_t version;           // kPianoDpuFlipVersion
  // in (surface == nullptr: back to the boot framebuffer, the rest ignored; flags == 0 for linear)
  void *surface;              // the IOSurface (an OSObject): the window cache's key; retained while it has a window
  void *memory;               // its IOMemoryDescriptor (retained and prepared while it has a window)
  uint64_t offset;            // the pixels' offset in that memory (IOSurface base offset)
  uint64_t rowBytes, width, height;
  uint32_t format;            // the IOSurface pixel format, e.g. 'BGRA'
  uint32_t planes;            // its plane count (0 or 1 for linear 'BGRA'; 2 for UBWC4 'BGRA')
  uint32_t copyUs;            // the caller's mean copy time so far (0: unknown): what a flip saves, for PianoDpu's log
  // Full-panel source ROI; zero width/height keeps the legacy native request.
  uint32_t sourceX, sourceY, sourceWidth, sourceHeight;
  // v5 extensions: UBWC4 metadata plane & hardware cursor overlay pipe
  uint32_t flags;             // kPianoDpuFlipFlag*
  uint32_t metaRowBytes;      // UBWC4 meta plane stride (bytes, multiple of 64)
  uint64_t metaOffset;        // UBWC4 meta plane byte offset in memory (4 KiB aligned)
  const void *cursorSurface;  // HW cursor IOSurface (cache key, retained while in cursor slot)
  void *cursorMemory;         // HW cursor IOMemoryDescriptor
  uint64_t cursorOffset;      // byte offset of cursor pixel (0, 0) in cursorMemory
  uint32_t cursorRowBytes;    // cursor pitch in bytes (64-byte aligned, >= cursorWidth * 4)
  uint32_t cursorWidth;       // cursor surface width
  uint32_t cursorHeight;      // cursor surface height
  int32_t cursorSrcX;         // visible cropped source X inside cursor surface
  int32_t cursorSrcY;         // visible cropped source Y inside cursor surface
  int32_t cursorSrcW;         // visible cropped width on panel (> 0 when CursorPresent)
  int32_t cursorSrcH;         // visible cropped height on panel (> 0 when CursorPresent)
  int32_t cursorDstX;         // panel X (>= 0, clipped)
  int32_t cursorDstY;         // panel Y (>= 0, clipped)
  // v6 extensions: 3-layer hardware overlay / MPO plane (Layer 1, staged between base VIG0+VIG1 and DMA0 HW cursor)
  const void *overlaySurface; // HW overlay IOSurface (cache key, retained while in overlay slot)
  void *overlayMemory;        // HW overlay IOMemoryDescriptor
  uint64_t overlayOffset;     // byte offset of overlay pixel (0, 0) in overlayMemory (64 B aligned; 4 KiB if UBWC4)
  uint32_t overlayRowBytes;   // overlay pitch in bytes (64 B aligned, >= overlayWidth * 4)
  uint32_t overlayWidth;      // overlay surface width
  uint32_t overlayHeight;     // overlay surface height
  uint32_t overlayFormat;     // overlay FourCC (e.g. 'BGRA')
  uint32_t overlayPlanes;     // overlay plane count (0 or 1 for linear; 2 for UBWC4)
  uint32_t overlayMetaRowBytes; // optional UBWC4 overlay meta stride
  uint64_t overlayMetaOffset; // optional UBWC4 overlay meta offset
  int32_t overlaySrcX;        // visible source X inside overlay surface
  int32_t overlaySrcY;        // visible source Y inside overlay surface
  int32_t overlaySrcW;        // visible source width (> 0 when OverlayPresent)
  int32_t overlaySrcH;        // visible source height (> 0 when OverlayPresent)
  int32_t overlayDstX;        // panel X (>= 0)
  int32_t overlayDstY;        // panel Y (>= 0)
  int32_t overlayDstW;        // panel width (> 0 when OverlayPresent; must equal overlaySrcW on DMA pipes)
  int32_t overlayDstH;        // panel height (> 0 when OverlayPresent; must equal overlaySrcH on DMA pipes)
  // out
  uint32_t result;            // PianoDpuFlipResult
  uint32_t latchUs;           // flush to latch
  uint32_t workUs;            // the CPU time of the flip itself (map, clean, program)
  uint32_t latched;           // 1 only after a new target latched; 0 for a reshow
  uint32_t outFlags;          // kPianoDpuFlipOut*
  uint64_t latchTimeAbs;      // mach_absolute_time() of the hardware vsync IRQ that latched this flip (0 if reshow/polled)
  uint64_t latchSeq;          // hardware vsync sequence number at latch (0 if none)
};

inline bool pianoDpuFlipResultFits(uint32_t bytes)
{
  return bytes >= offsetof(PianoDpuFlipRequest, result) + sizeof(uint32_t);
}

inline const char *pianoDpuFlipResultName(uint32_t r)
{
  static const char *const names[kPianoDpuFlipResults] = {"shown", "off", "format", "planes", "size", "stride", "align", "memory",
                                                           "slots", "clean", "latch", "fault", "underrun", "version", "paused", "ubwc",
                                                           "cursor-off", "cursor-transient", "ubwc-transient", "overlay-off"};
  return r < kPianoDpuFlipResults ? names[r] : "?";
}

// True only when a flip failure indicates a DPU/hardware revert or service-level shutdown
// that must disable UBWC zero-copy scanout. Non-fatal per-frame refusals (latch timeout,
// cursor-off, cursor-transient, ubwc-transient) keep State::ready and never disable base UBWC scanout.
inline bool pianoDpuFlipIsFatalForUbwc(uint32_t result, bool ubwc)
{
  return result == kPianoDpuFlipUbwc ||
         result == kPianoDpuFlipFault ||
         result == kPianoDpuFlipUnderrun ||
         (ubwc && result == kPianoDpuFlipOff);
}

// How a surface's memory is prepared (wired) by a driver that is not its only holder: PianoDpu for a window, NativeGopDisplay's copy
// for its kept map. XNU's IOGeneralMemoryDescriptor remembers a FIRST prepare of kIODirectionOut as "prepared read only" until the last
// complete, and refuses every later prepare that may write (kIODirectionNone: the memory's own direction, InOut for an IOSurface) with
// kIOReturnNotWritable and an "IOMemoryDescriptor ... prepared read only" report. So a read-only first holder locks the others out:
// 2026-11-15 (zcflip1, zcflip-nc1) PianoDpu's windows prepared WindowServer's three frames kIODirectionOut at the first flips, kept
// them for reuse, and every later copy of a frame failed to map (black for the rest of the boot). The rule: prepare with the memory's
// own direction; read-only only when that is refused (someone else made it read-only, or it cannot be written). prepare(readOnly)
// returns true on success. pianoPrepareNone: not prepared (nothing to complete).
enum PianoPrepared : uint8_t { pianoPrepareNone = 0, pianoPrepareShared, pianoPrepareReadOnly };
template <class Prepare>
inline PianoPrepared pianoPrepareSurface(Prepare prepare)
{
  if (prepare(false)) return pianoPrepareShared;
  if (prepare(true)) return pianoPrepareReadOnly;
  return pianoPrepareNone;
}

#endif
