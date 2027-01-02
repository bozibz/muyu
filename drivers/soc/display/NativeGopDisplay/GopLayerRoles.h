// SPDX-License-Identifier: BSD-2-Clause-Patent
// GopLayerRoles.h: IOMFB swap slots -> composition roles (layer 0 the desktop, layer 1 the cursor). Portable (gop_host.cpp).
//
// QuartzCore 27.3 (CA::WindowServer::AppleDisplay::update_display_limits) reads IOMFBNumLayers.MaxNumLayers as "> 1"
// to enable cursor layer detachment onto its own swap slot. When MaxNumLayers == 2, CA can also place desktops or
// other layers on non-zero slots; LayerRoles maps swap slots dynamically back to logical layer 0 (desktop) and
// layer 1 (cursor), while slots 2..3 pass through for lifetime tracking without silent mis-composition.
#pragma once
#include <stdint.h>
#include "GopCompose.h"

namespace gopcompose {

enum class SlotKind : uint8_t { none = 0, base = 1, cursor = 2, other = 3 };

inline SlotKind slotKind(unsigned slot, uint32_t format, uint64_t width, uint64_t height, uint64_t panelWidth,
                         uint64_t panelHeight)
{
  (void)slot;
  const bool rgb = baseFormat(format) || format == kFormatBGRALossless;
  if (rgb && width == panelWidth && height == panelHeight)
    return SlotKind::base;
  if ((format == kFormatBGRA || format == kFormatBGRALossless) && width > 0 && height > 0 && width <= 512 &&
      height <= 512)
    return SlotKind::cursor;
  // Scaled HiDPI desktops (e.g. 2844x1898 -> 3200x2136) do not equal native panel dimensions;
  // treat them as SlotKind::base so LayerRoles does not clear layer 0 to nullptr and freeze scanout.
  if (rgb && width > 0 && height > 0 && (width > 512 || height > 512) && width <= 8192 && height <= 8192)
    return SlotKind::base;
  return SlotKind::other;
}

// 3-layer classification (piano-dpu-multilayer=1, MaxNumLayers=3): distinguish actual WindowServer
// hardware cursors (which set valid IOSurface::getImageOriginAndExtents) from <=512x512 content
// overlay windows (PiP/banners/popups, which leave origin/extents zeroed). Ambiguous <=512x512
// non-cursor surfaces classify as SlotKind::other so verify_swap() rejects them fail-closed instead
// of misrouting them to the 0x602 straight-alpha DMA0 cursor path.
inline SlotKind slotKindMultiLayer(unsigned slot, uint32_t format, uint64_t width, uint64_t height,
                                   uint64_t panelWidth, uint64_t panelHeight, bool hasCursorExtents)
{
  (void)slot;
  const bool rgb = baseFormat(format) || format == kFormatBGRALossless;
  if (rgb && width == panelWidth && height == panelHeight)
    return SlotKind::base;
  if ((format == kFormatBGRA || format == kFormatBGRALossless) && width > 0 && height > 0 &&
      width <= 512 && height <= 512)
    return hasCursorExtents ? SlotKind::cursor : SlotKind::other;
  if (rgb && width > 0 && height > 0 && (width > 512 || height > 512) && width <= 8192 && height <= 8192)
    return SlotKind::base;
  return SlotKind::other;
}

struct MultiLayerSlots {
  unsigned baseSlot = kLayers;
  unsigned overlaySlot = kLayers;
  unsigned cursorSlot = kLayers;
  unsigned contentCount = 0;
  unsigned cursorCount = 0;
  unsigned otherCount = 0;
  bool zOrderValid = false;
};

// Strictly preserve IOMFB Z-order: lowest content slot -> base (VIG0+VIG1 stage 5),
// second content slot -> overlay (DMA1/2 stage 6, strictly baseSlot < overlaySlot),
// cursor -> topmost (DMA0 stage 6/7, strictly above every active content slot).
inline MultiLayerSlots pickMultiLayerSlots(const SlotKind kinds[kLayers])
{
  MultiLayerSlots s{};
  for (unsigned i = 0; i < kLayers; ++i) {
    if (kinds[i] == SlotKind::base) {
      if (s.baseSlot == kLayers)
        s.baseSlot = i;
      else if (s.overlaySlot == kLayers)
        s.overlaySlot = i;
      ++s.contentCount;
    } else if (kinds[i] == SlotKind::cursor) {
      s.cursorSlot = i;
      ++s.cursorCount;
    } else if (kinds[i] == SlotKind::other) {
      ++s.otherCount;
    }
  }
  const bool baseOverlayOk = (s.overlaySlot == kLayers) || (s.baseSlot < s.overlaySlot);
  const bool cursorTopOk = (s.cursorSlot == kLayers) ||
                           ((s.baseSlot == kLayers || s.cursorSlot > s.baseSlot) &&
                            (s.overlaySlot == kLayers || s.cursorSlot > s.overlaySlot));
  s.zOrderValid = (s.otherCount == 0u) && (s.contentCount <= 2u) && (s.cursorCount <= 1u) &&
                  baseOverlayOk && cursorTopOk;
  return s;
}

inline unsigned cursorKindSlot(const SlotKind kinds[kLayers])
{
  unsigned pick = kLayers;
  for (unsigned i = 0; i < kLayers; ++i)
    if (kinds[i] == SlotKind::cursor)
      pick = i;  // CA's later slot is the upper glyph when more than one is present
  return pick;
}

inline uint32_t roleReadySlots(uint32_t ready, unsigned baseSlot, unsigned cursorSlot = 1)
{
  return (baseSlot < kLayers ? (ready >> baseSlot & 1u) : 0u) |
         (cursorSlot < kLayers ? ((ready >> cursorSlot & 1u) << 1) : 0u);
}

struct LayerRoles {
  static constexpr unsigned kNoSlot = kLayers;
  static constexpr uint8_t kReady = 0x80;
  SlotKind kind[kLayers] = {};
  uint8_t baseSlot = 0;

  SlotKind role(unsigned slot) const { return SlotKind(uint8_t(kind[slot]) & ~kReady); }

  unsigned cursorSlot() const
  {
    unsigned pick = kNoSlot;
    for (unsigned i = 0; i < kLayers; ++i)
      if (role(i) == SlotKind::cursor)
        pick = i;
    return pick;
  }

  uint32_t readyRoles() const
  {
    uint32_t ready = 0;
    for (unsigned i = 0; i < kLayers; ++i)
      if (uint8_t(kind[i]) & kReady)
        ready |= 1u << i;
    return roleReadySlots(ready, baseSlot, cursorSlot());
  }

  // `in`: raw IOMFB swap. `kinds`: classification of each changed slot.
  // `retained`: current Pipeline::layers (slot 2 retains a second pending low-slot desktop behind active base).
  SwapLayers resolve(const SwapLayers &in, const SlotKind kinds[kLayers], const LayerState *retained = nullptr,
                     uint32_t ready = 0)
  {
    const unsigned previousCursor = cursorSlot();
    for (unsigned i = 0; i < kLayers; ++i) {
      if (in.mask >> i & 1)
        kind[i] = in.surface[i] ? kinds[i] : SlotKind::none;
      if ((ready >> i & 1) && role(i) != SlotKind::none)
        kind[i] = SlotKind(uint8_t(kind[i]) | kReady);
    }
    SwapLayers out;
    out.cursor = in.cursor;
    unsigned pick = kNoSlot;
    if (baseSlot < kLayers && role(baseSlot) == SlotKind::base)
      pick = baseSlot;  // a second desktop stays pending until the active base's slot clears
    else
      for (unsigned i = 0; i < kLayers && pick == kNoSlot; ++i)
        if (role(i) == SlotKind::base)
          pick = i;
    if (pick != kNoSlot) {
      const bool moved = pick != baseSlot;
      const void *surface = nullptr;
      if (in.mask >> pick & 1)
        surface = in.surface[pick];
      else if (moved && retained)
        surface = pick < 2 ? retained->surface[2] : retained->surface[pick];
      if (surface && (moved || (in.mask >> pick & 1))) {
        out.mask |= 1;
        out.surface[0] = surface;
        if (pick == 0 && (in.mask & 1)) {
          out.geometry = in.geometry;
          out.dirty = in.dirty;
        }
        // else: promoted/pending frame has no slot-0 damage or scaler geometry: compose whole.
      }
      baseSlot = uint8_t(pick);
    } else if (in.mask >> baseSlot & 1) {  // active desktop slot cleared and no other slot holds a desktop: layer 0 off
      out.mask |= 1;
      baseSlot = 0;
    }
    const unsigned cursor = cursorSlot();
    if (cursor != previousCursor || (cursor != kNoSlot && (in.mask >> cursor & 1))) {
      out.mask |= 2;
      if (cursor != kNoSlot) {
        if (in.mask >> cursor & 1)
          out.surface[1] = in.surface[cursor];
        else if (retained)
          out.surface[1] = cursor >= 2 ? retained->surface[cursor] : retained->surface[1];
        if (cursor != 1 && (in.geometryMask >> cursor & 1)) {
          out.cursor.source = in.source[cursor];
          out.cursor.destination = in.destination[cursor];
        }
      }
    }
    for (unsigned i = 2; i < kLayers; ++i)
      if (in.mask >> i & 1) {
        out.mask |= 1u << i;
        out.surface[i] = in.surface[i];
      }
    // Retain a second low-slot desktop (i != baseSlot) in unused role-2 so clears of active slot promote cleanly
    // even if unchanged. Never mirror baseSlot into slot 2 or churn slot 2 on pure cursor swaps.
    if (role(2) == SlotKind::none)
      for (unsigned i = 0; i < 2; ++i)
        if (i != baseSlot && (in.mask >> i & 1)) {
          if (role(i) == SlotKind::base) {
            out.mask |= 4;
            out.surface[2] = in.surface[i];
          } else if (!retained || retained->surface[2] != nullptr) {
            out.mask |= 4;
            out.surface[2] = nullptr;
          }
        }
    return out;
  }

  // 3-layer hardware composition resolver (piano-dpu-multilayer=1, MaxNumLayers=3):
  // maps IOMFB swap slots strictly in ascending Z-order to:
  //   logical 0 = primary desktop (VIG0+VIG1, lower content slot)
  //   logical 1 = HW cursor (DMA0, topmost cursor slot)
  //   logical 2 = HW overlay MPO (DMA1+DMA2, higher content slot, pickBase < pickOverlay, contentOverlayValid=true)
  SwapLayers resolveMultiLayer(const SwapLayers &in, const SlotKind kinds[kLayers],
                               const LayerState *retained = nullptr, uint32_t ready = 0)
  {
    const unsigned previousBase = baseSlot;
    const unsigned previousCursor = cursorSlot();
    unsigned previousOverlay = kNoSlot;
    for (unsigned i = 0; i < kLayers; ++i)
      if (i != previousBase && role(i) == SlotKind::base) {
        previousOverlay = i;
        break;
      }
    for (unsigned i = 0; i < kLayers; ++i) {
      if (in.mask >> i & 1)
        kind[i] = in.surface[i] ? kinds[i] : SlotKind::none;
      if ((ready >> i & 1) && role(i) != SlotKind::none)
        kind[i] = SlotKind(uint8_t(kind[i]) | kReady);
    }

    SwapLayers out;
    out.cursor = in.cursor;
    out.contentOverlayValid = true;

    SlotKind curKinds[kLayers] = {};
    for (unsigned i = 0; i < kLayers; ++i)
      curKinds[i] = role(i);
    const MultiLayerSlots picked = pickMultiLayerSlots(curKinds);
    const unsigned pickBase = picked.baseSlot;
    const unsigned pickOverlay = picked.overlaySlot;

    auto retainedSurfaceFor = [&](unsigned slot) -> const void * {
      if (!retained) return nullptr;
      if (slot == previousBase) return retained->surface[0];
      if (slot == previousOverlay) return retained->surface[2];
      return nullptr;
    };
    auto retainedGeomFor = [&](unsigned slot) -> BaseGeometry {
      if (!retained) return {};
      if (slot == previousBase) return retained->geometry;
      if (slot == previousOverlay) return retained->contentOverlayGeom;
      return {};
    };

    if (pickBase != kNoSlot) {
      const bool moved = pickBase != previousBase;
      const void *surface = (in.mask >> pickBase & 1) ? in.surface[pickBase] : (moved ? retainedSurfaceFor(pickBase) : nullptr);
      if (surface && (moved || (in.mask >> pickBase & 1))) {
        out.mask |= 1u;
        out.surface[0] = surface;
        if (in.geometryMask >> pickBase & 1) {
          out.geometry.source = in.source[pickBase];
          out.geometry.destination = in.destination[pickBase];
        } else if (moved) {
          out.geometry = retainedGeomFor(pickBase);
        }
        if (pickBase == 0 && (in.mask & 1))
          out.dirty = in.dirty;
      }
      baseSlot = uint8_t(pickBase);
    } else if (in.mask >> previousBase & 1) {
      out.mask |= 1u;
      baseSlot = 0;
    }

    const unsigned cursor = picked.cursorSlot;
    if (cursor != previousCursor || (cursor != kNoSlot && (in.mask >> cursor & 1))) {
      out.mask |= 2u;
      if (cursor != kNoSlot) {
        if (in.mask >> cursor & 1)
          out.surface[1] = in.surface[cursor];
        else if (retained)
          out.surface[1] = retained->surface[1];
        if (in.geometryMask >> cursor & 1) {
          out.cursor.source = in.source[cursor];
          out.cursor.destination = in.destination[cursor];
        }
      }
    }

    if (pickOverlay != kNoSlot) {
      const bool moved = pickOverlay != previousOverlay;
      if (moved || (in.mask >> pickOverlay & 1)) {
        const void *ovSurf = (in.mask >> pickOverlay & 1) ? in.surface[pickOverlay] : retainedSurfaceFor(pickOverlay);
        if (ovSurf) {
          out.mask |= 4u;
          out.surface[2] = ovSurf;
          if (in.geometryMask >> pickOverlay & 1) {
            out.contentOverlayGeom.source = in.source[pickOverlay];
            out.contentOverlayGeom.destination = in.destination[pickOverlay];
          } else {
            out.contentOverlayGeom = retainedGeomFor(pickOverlay);
          }
        }
      }
    } else if (previousOverlay != kNoSlot || (retained && retained->contentOverlayActive && retained->surface[2] != nullptr)) {
      out.mask |= 4u;
      out.surface[2] = nullptr;
    }

    if (in.mask >> 3 & 1) {
      out.mask |= 8u;
      out.surface[3] = in.surface[3];
    }
    return out;
  }
};

static_assert(sizeof(LayerRoles) == 5 && alignof(LayerRoles) == 1, "LayerRoles must stay byte-packed");

}  // namespace gopcompose
