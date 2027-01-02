/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SURFACE_PIXELS_H
#define SURFACE_PIXELS_H
#include <stdint.h>

/* Where the pixels of an IOSurface's plane lie, for everyone who touches them: the Metal driver in each process and the display.
 *
 * A plane with a compression type ('&BGA', '&b38', ...) is laid out for Apple's GPU. Its creator only provides the room, and what goes in
 * there is decided here: Qualcomm's compression (UBWC 4.0/5.0, identical plane-0 tile and metadata flags layout on SM8635 A735 / DPU 10.x)
 * where the GPU and the display both take it, else plain rows from the plane's offset on.
 *
 * UBWC: a byte of flags for each block of 16 x 4 pixels, then the pixels in tiles, as Mesa lays them out (fdl6_layout_image,
 * DRM_FORMAT_MOD_QCOM_COMPRESSED) and the display controller reads them (Linux dpu_formats.c). The pixels are R, G, B, A in this order,
 * whatever the surface's format says: the display reads no other (mdp_format.c, ABGR8888 and ARGB8888). */
/* IOSurfaceGetCompressionTypeOfPlane, IOSurface::getCompressionTypeOfPlane, as Core Animation sets them (CA::SurfaceUtil::
 * create_htpc_plane_dict, create_agx_plane_dict, create_universal_plane_dict). WindowServer's frames are Agx where MobileGestalt knows no
 * universal compression, as here: 3392 x 2400 in rows of 13568 bytes, 4 bytes an element. */
enum { SurfaceCompressionHtpc = 1, SurfaceCompressionAgx = 2, SurfaceCompressionUniversal = 3, SurfaceCompressionUniversalLossy = 4 };

struct SurfacePlane {                                   /* as IOSurface describes it */
    uint64_t offset, width, height, bytesPerRow;        /* Htpc: no row length; Universal: that of a row of tiles */
    uint32_t bytesPerElement, elementPixels;            /* Universal: an element is a tile */
    uint32_t compressionType, planes;                   /* planes: of the surface */
    uint64_t surfaceBytes;                              /* the surface's whole allocation */
};
struct SurfacePixels {
    uint64_t offset, bytesPerRow;
    uint32_t bytesPerPixel;                             /* zero when a pixel is not whole bytes */
    uint32_t flagsBytesPerRow;                          /* zero: plain rows */
    uint64_t flagsBytes;                                /* the flags lie right before the pixels */
};

static constexpr uint64_t surfaceAlign(uint64_t value, uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }
static constexpr SurfacePixels surfacePixels(const SurfacePlane &plane)
{
    const uint32_t pixels = plane.elementPixels ? plane.elementPixels : 1;
    const uint32_t bytesPerPixel = plane.bytesPerElement % pixels ? 0 : plane.bytesPerElement / pixels;
    const uint64_t rowBytes = plane.width * bytesPerPixel;
    if (plane.compressionType && plane.planes == 1 && bytesPerPixel == 4 && plane.width >= 64 && plane.offset % 4096 == 0) {
        const uint64_t flagsRow = surfaceAlign(surfaceAlign(plane.width, 16) / 16, 64);
        const uint64_t flags = surfaceAlign(flagsRow * surfaceAlign(surfaceAlign(plane.height, 4) / 4, 16), 4096);
        const uint64_t row = surfaceAlign(rowBytes, 256), tiles = surfaceAlign(row * surfaceAlign(plane.height, 16), 4096);
        if (plane.offset + flags + tiles <= plane.surfaceBytes)
            return {plane.offset + flags, row, bytesPerPixel, static_cast<uint32_t>(flagsRow), flags};
    }
    const bool rows = !plane.compressionType || plane.compressionType == SurfaceCompressionAgx;
    return {plane.offset, rows ? plane.bytesPerRow : surfaceAlign(rowBytes, 64), bytesPerPixel, 0, 0};
}
#endif
