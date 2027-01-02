// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-Copy Direct Output eligibility verification and SMMU L3 leaf maintenance helpers.
#pragma once
#include <stdint.h>
#include "VideoDirectAttributes.h"
#include "VideoDirectMode.h"
#include "VideoSmmu.h"

namespace pianovideo {
namespace direct {

struct SurfaceDesc {
  uint32_t id = 0;
  uint32_t format = 0;
  uint32_t planes = 0;
  uint64_t allocOffset = 0;
  uint64_t allocSize = 0;
  uint64_t memLen = 0;
  bool cacheable = true;
  struct Plane {
    uint64_t width = 0;
    uint64_t height = 0;
    uint64_t offset = 0;
    uint64_t stride = 0;
    uint32_t addrFmt = 0; // 0 = linear, non-zero = compressed/tiled/UBWC
  } plane[2] = {};
};

struct Requirements {
  uint32_t codedW = 0;
  uint32_t codedH = 0;
  uint32_t cropX = 0;
  uint32_t cropY = 0;
  uint32_t stride = 0;
  uint32_t uvOffset = 0;
  uint32_t rawBytes = 0;
  uint32_t format = 0x34323076u;
  unsigned bitDepth = 8u;
};

constexpr bool needsCopybackOverride(bool dmaCoherent)
{
  // Avoid overriding IOSurface WIMG attributes to kIOMapCopybackCache on dma-coherent SMMU paths.
  return !dmaCoherent;
}

constexpr bool needsCacheMaint(bool dmaCoherent, bool mappingCacheable)
{
  // Skip redundant CPU DC CIVAC flushes on dma-coherent zero-copy paths; keep them when non-coherent.
  return !dmaCoherent && mappingCacheable;
}

constexpr Requirements requirementsFor(uint32_t width, uint32_t height, uint32_t codedW, uint32_t codedH,
                                       uint32_t cropX, uint32_t cropY, unsigned bitDepth,
                                       const color::Cicp *cicp = nullptr)
{
  const PixelBufferAttrs a = attributesFor(width, height, codedW, codedH, bitDepth, cicp);
  Requirements r;
  r.codedW = codedW ? codedW : session::alignUp(width, 16u);
  r.codedH = codedH ? codedH : session::alignUp(height, 16u);
  r.cropX = cropX;
  r.cropY = cropY;
  r.stride = a.expectedStride;
  r.uvOffset = a.expectedUvOffset;
  r.rawBytes = a.expectedRawBytes;
  r.format = a.pixelFormat;
  r.bitDepth = bitDepth ? bitDepth : 8u;
  return r;
}

inline bool checkEligible(const Requirements &req, const SurfaceDesc &surf, RejectReason &reason)
{
  reason = RejectReason::None;
  if (req.cropX || req.cropY) {
    reason = RejectReason::CropNonZero;
    return false;
  }
  if (surf.format != req.format) {
    reason = RejectReason::BadFormat;
    return false;
  }
  if (surf.planes != 2u) {
    reason = RejectReason::BadPlanes;
    return false;
  }
  if (surf.plane[0].addrFmt != 0u || surf.plane[1].addrFmt != 0u) {
    reason = RejectReason::BadAddrFormat;
    return false;
  }
  if (surf.allocOffset > surf.memLen || surf.plane[0].offset > surf.memLen - surf.allocOffset) {
    reason = RejectReason::SizeTooSmall;
    return false;
  }
  const uint64_t baseOff = surf.allocOffset + surf.plane[0].offset;
  if ((baseOff & kVideoIommuGranuleMask) != 0ull) {
    reason = RejectReason::OffsetNotAligned4K;
    return false;
  }
  if (surf.plane[0].stride != req.stride || surf.plane[1].stride != req.stride) {
    reason = RejectReason::StrideMismatch;
    return false;
  }
  if (surf.plane[1].offset <= surf.plane[0].offset ||
      (surf.plane[1].offset - surf.plane[0].offset) != uint64_t(req.uvOffset)) {
    reason = RejectReason::UvOffsetMismatch;
    return false;
  }
  if (!req.rawBytes || !surf.memLen || uint64_t(req.rawBytes) > surf.memLen - baseOff) {
    reason = RejectReason::SizeTooSmall;
    return false;
  }
  const uint32_t uvRows = (req.bitDepth == 10u) ? session::p010UvScanlines(req.codedH) : session::nv12UvScanlines(req.codedH);
  const uint64_t minPayload = uint64_t(req.uvOffset) + uint64_t(req.stride) * uint64_t(uvRows);
  if (surf.allocSize &&
      (surf.plane[0].offset > surf.allocSize || minPayload > surf.allocSize - surf.plane[0].offset)) {
    reason = RejectReason::SizeTooSmall;
    return false;
  }
  return true;
}

template <class CleanFn>
inline void cleanL3Range(vsmmu::Tables &t, uint32_t iovaBase, unsigned pageCount, CleanFn clean)
{
  if (!t.cpu || !pageCount) return;
  clean(t.cpu, kVideoIommuGranule); // L1
  const uint64_t firstL2 = uint64_t(iovaBase) >> 21;
  const uint64_t lastL2 = (uint64_t(iovaBase) + uint64_t(pageCount - 1u) * kVideoIommuGranule) >> 21;
  for (uint64_t idx = firstL2; idx <= lastL2; ++idx) {
    const unsigned l1i = unsigned(idx >> 9);
    const unsigned l2i = unsigned(idx & 511u);
    if (l1i > 3u || (t.cpu[l1i] & 3u) != vsmmu::kDescTable) continue;
    const int l2Idx = vsmmu::findTablePage(t, t.cpu[l1i]);
    if (l2Idx < 0) continue;
    clean(t.cpu + unsigned(l2Idx) * 512u, kVideoIommuGranule);
    const int l3Idx = vsmmu::findTablePage(t, t.cpu[unsigned(l2Idx) * 512u + l2i]);
    if (l3Idx >= 0) clean(t.cpu + unsigned(l3Idx) * 512u, kVideoIommuGranule);
  }
}

// Under the serialized native owner. A page-table edit may stop midway,
// so even an unsuccessful batch must publish and invalidate what changed.
// A caller may release the backing only on success or after a full detach.
struct UnmapBatch {
  bool touched = false;
  bool complete = true;

  template <class Clean>
  void record(bool cleared, vsmmu::Tables &t, uint32_t iova, unsigned pages, Clean clean)
  {
    touched = true;
    if (!cleared || !t.cpu || !pages) complete = false;
    cleanL3Range(t, iova, pages, clean);
  }

  template <class Sync>
  bool canRelease(Sync sync) const
  {
    return !touched || (sync() && complete);
  }
};

}  // namespace direct
}  // namespace pianovideo
