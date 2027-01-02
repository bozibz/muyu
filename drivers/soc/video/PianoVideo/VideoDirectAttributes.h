// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-Copy Direct Output Dpba pixel buffer attribute calculation for SM8635 Iris 3.0 linear NV12 / P010,
// including HDR10 PQ / HLG / BT.2020 / Display P3 CICP IOSurfaceProperties passthrough.
#pragma once
#include <stdint.h>
#include "VideoBuffers.h"
#include "VideoColor.h"

namespace pianovideo {
namespace direct {

struct PixelBufferAttrs {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t pixelFormat = 0x34323076u; // '420v'/'420f' (8-bit) or 'x420'/'xf20' (10-bit)
  uint32_t bytesPerRowAlignment = 128u;
  uint32_t planeAlignment = 4096u;
  uint32_t extendedPixelsRight = 0;
  uint32_t extendedPixelsBottom = 0;
  uint32_t expectedStride = 0;
  uint32_t expectedUvOffset = 0;
  uint32_t expectedRawBytes = 0;
  const char *ycbcrMatrix = nullptr;
  const char *colorPrimaries = nullptr;
  const char *transferFunction = nullptr;
  bool fullRange = false;
};

constexpr PixelBufferAttrs attributesFor(uint32_t width, uint32_t height, uint32_t codedW, uint32_t codedH,
                                         unsigned bitDepth, const color::Cicp *cicp = nullptr)
{
  PixelBufferAttrs a;
  const bool tenBit = (bitDepth == 10u);
  const uint32_t cw = codedW ? codedW : session::alignUp(width, 16u);
  const uint32_t ch = codedH ? codedH : session::alignUp(height, 16u);
  const uint32_t scanlines = tenBit ? session::p010Scanlines(ch) : session::nv12Scanlines(ch);
  const color::AppleColor ac = (cicp && cicp->valid) ? color::toAppleColor(*cicp) : color::AppleColor{};
  a.width = width;
  a.height = height;
  a.fullRange = ac.fullRange;
  a.pixelFormat = color::applePixelFormat(tenBit, ac.fullRange);
  a.bytesPerRowAlignment = tenBit ? 256u : 128u;
  a.planeAlignment = 4096u;
  a.extendedPixelsRight = (cw > width) ? (cw - width) : 0u;
  a.extendedPixelsBottom = (scanlines > height) ? (scanlines - height) : 0u;
  a.expectedStride = tenBit ? session::p010Stride(cw) : session::nv12Stride(cw);
  a.expectedUvOffset = tenBit ? session::p010UvOffset(cw, ch) : session::nv12UvOffset(cw, ch);
  a.expectedRawBytes = tenBit ? session::p010Bytes(cw, ch) : session::nv12Bytes(cw, ch);
  a.ycbcrMatrix = ac.ycbcrMatrix;
  a.colorPrimaries = ac.colorPrimaries;
  a.transferFunction = ac.transferFunction;
  return a;
}

template <class PlistT>
inline int buildIosurfacePropertiesDict(PlistT &p, const PixelBufferAttrs &a)
{
  int k[4] = {};
  int v[4] = {};
  unsigned n = 0u;
  if (a.expectedRawBytes) {
    // CoreVideo allocates the larger of IOSurfaceAllocSize and the size computed from planes (erhai Sm8750VideoVTContract.h:68).
    k[n] = p.string("IOSurfaceAllocSize");
    v[n] = p.integer(int64_t(a.expectedRawBytes));
    ++n;
  }
  if (a.ycbcrMatrix) {
    k[n] = p.string("IOSurfaceYCbCrMatrix");
    v[n] = p.string(a.ycbcrMatrix);
    ++n;
  }
  if (a.colorPrimaries) {
    k[n] = p.string("IOSurfaceColorPrimaries");
    v[n] = p.string(a.colorPrimaries);
    ++n;
  }
  if (a.transferFunction) {
    k[n] = p.string("IOSurfaceTransferFunction");
    v[n] = p.string(a.transferFunction);
    ++n;
  }
  return p.dict(n ? k : nullptr, n ? v : nullptr, n);
}

template <class PlistT>
inline int buildDpbaDict(PlistT &p, const PixelBufferAttrs &a)
{
  const int fmt = p.integer(int(a.pixelFormat));
  const int iosProps = buildIosurfacePropertiesDict(p, a);
  int keys[8] = {
    p.string("Width"),
    p.string("Height"),
    p.string("PixelFormatType"),
    p.string("BytesPerRowAlignment"),
    p.string("PlaneAlignment"),
    p.string("IOSurfaceProperties"),
    0,
    0,
  };
  int values[8] = {
    p.integer(int(a.width)),
    p.integer(int(a.height)),
    p.array(&fmt, 1),
    p.integer(int(a.bytesPerRowAlignment)),
    p.integer(int(a.planeAlignment)),
    iosProps,
    0,
    0,
  };
  unsigned nkeys = 6u;
  if (a.extendedPixelsBottom) {
    keys[nkeys] = p.string("ExtendedPixelsBottom");
    values[nkeys] = p.integer(int(a.extendedPixelsBottom));
    ++nkeys;
  }
  if (a.extendedPixelsRight) {
    keys[nkeys] = p.string("ExtendedPixelsRight");
    values[nkeys] = p.integer(int(a.extendedPixelsRight));
    ++nkeys;
  }
  return p.dict(keys, values, nkeys);
}

constexpr bool dpbaPaddingChanged(uint32_t prevRight, uint32_t prevBottom, uint32_t prevAlloc,
                                  const PixelBufferAttrs &next)
{
  return next.extendedPixelsRight != prevRight ||
         next.extendedPixelsBottom != prevBottom ||
         next.expectedRawBytes != prevAlloc;
}

}  // namespace direct
}  // namespace pianovideo
