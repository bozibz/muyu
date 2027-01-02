// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Unified multi-codec config and framing bridge (AVC/HEVC/AV1/VP9) for Iris 3.0 VT.
#pragma once
#include <stdint.h>
#include "../VideoBuffers.h"
#include "../VideoColor.h"
#include "PianoVideoAVC.h"
#include "PianoVideoHEVC.h"
#include "PianoVideoAV1.h"
#include "PianoVideoVP9.h"

namespace pianovideo { namespace codec {

struct Config {
  session::Codec kind = session::Codec::Avc;
  uint32_t fourcc = 0;
  uint32_t width = 0, height = 0, codedWidth = 0, codedHeight = 0, bitDepth = 8;
  uint32_t cropLeft = 0, cropTop = 0, cropRight = 0, cropBottom = 0;
  color::Cicp color;
  avc::Config avc;
  hevc::Config hevc;
  av1::Config av1;
  vp9::Config vp9;

  bool valid() const {
    return kind == session::Codec::Avc  ? avc.valid()
         : kind == session::Codec::Hevc ? hevc.valid()
         : kind == session::Codec::Av1  ? av1.valid()
         : kind == session::Codec::Vp9  ? vp9.valid()
                                        : false;
  }
  bool same(const Config &v) const {
    if (!valid() || kind != v.kind || bitDepth != v.bitDepth) return false;
    return kind == session::Codec::Avc  ? avc.same(v.avc)
         : kind == session::Codec::Hevc ? hevc.same(v.hevc)
         : kind == session::Codec::Av1  ? av1.same(v.av1)
                                        : vp9.same(v.vp9);
  }
  uint32_t hfiProfile() const {
    return kind == session::Codec::Avc  ? avc.hfiProfile()
         : kind == session::Codec::Hevc ? hevc.hfiProfile()
         : kind == session::Codec::Av1  ? av1.hfiProfile()
                                        : vp9.hfiProfile();
  }
  uint32_t hfiLevel() const {
    return kind == session::Codec::Avc  ? avc.hfiLevel()
         : kind == session::Codec::Hevc ? hevc.hfiLevel()
         : kind == session::Codec::Av1  ? av1.hfiLevel()
                                        : vp9.hfiLevel();
  }
  uint32_t hfiTier() const {
    return kind == session::Codec::Hevc ? hevc.hfiTier()
         : kind == session::Codec::Av1  ? av1.hfiTier()
                                        : 0u;
  }
  uint32_t pocType() const { return kind == session::Codec::Avc ? avc.pocType : 0u; }

  void clear() {
    memset(this, 0, sizeof(*this));
    kind = session::Codec::Avc;
    bitDepth = 8;
    hevc.lengthSize = 4;
  }
  void syncAvcInPlace() {
    kind = session::Codec::Avc;
    bitDepth = 8;
    width = avc.s.width; height = avc.s.height;
    codedWidth = avc.s.codedWidth; codedHeight = avc.s.codedHeight;
    cropLeft = avc.s.cropLeft; cropTop = avc.s.cropTop; cropRight = avc.s.cropRight; cropBottom = avc.s.cropBottom;
    if (avc.s.color != nal::Unspecified) color = color::unpackHfiSignalColorInfo(avc.s.color);
  }
  void syncHevcInPlace() {
    kind = session::Codec::Hevc;
    bitDepth = hevc.s.bitDepth ? hevc.s.bitDepth : 8u;
    width = hevc.s.width; height = hevc.s.height;
    codedWidth = session::alignUp(hevc.s.codedWidth, 16); codedHeight = session::alignUp(hevc.s.codedHeight, 16);
    cropLeft = hevc.s.cropLeft; cropTop = hevc.s.cropTop; cropRight = hevc.s.cropRight; cropBottom = hevc.s.cropBottom;
    if (hevc.s.color != nal::Unspecified) color = color::unpackHfiSignalColorInfo(hevc.s.color);
  }
  uint32_t pixelFormat() const {
    return color::applePixelFormat(bitDepth == 10u, color.valid && color.fullRange);
  }
  void syncAv1InPlace() {
    kind = session::Codec::Av1;
    bitDepth = av1.bitDepth ? av1.bitDepth : 8u;
    width = av1.width; height = av1.height;
    codedWidth = session::alignUp(av1.width, 16); codedHeight = session::alignUp(av1.height, 16);
    cropLeft = cropTop = cropRight = cropBottom = 0;
  }
  void syncVp9InPlace() {
    kind = session::Codec::Vp9;
    bitDepth = vp9.bitDepth ? vp9.bitDepth : 8u;
    width = vp9.width; height = vp9.height;
    codedWidth = session::alignUp(vp9.width, 16); codedHeight = session::alignUp(vp9.height, 16);
    cropLeft = cropTop = cropRight = cropBottom = 0;
  }

  void syncAvc(const avc::Config &a) {
    avc = a;
    syncAvcInPlace();
  }
  void syncHevc(const hevc::Config &h) {
    hevc = h;
    syncHevcInPlace();
  }
  void syncAv1(const av1::Config &a) {
    av1 = a;
    syncAv1InPlace();
  }
  void syncVp9(const vp9::Config &v) {
    vp9 = v;
    syncVp9InPlace();
  }

  bool accessUnit(const uint8_t *p, uint32_t n, bool *isKey = nullptr, bool *showFrame = nullptr) const {
    if (kind == session::Codec::Avc) {
      avc::Picture pic;
      if (!avc::accessUnit(p, n, avc, &pic)) return false;
      if (isKey) *isKey = pic.idr;
      if (showFrame) *showFrame = true;
      return true;
    }
    if (kind == session::Codec::Hevc) {
      hevc::Picture pic;
      if (!hevc::accessUnit(p, n, hevc, &pic)) return false;
      if (isKey) *isKey = pic.irap;
      if (showFrame) *showFrame = true;
      return true;
    }
    if (kind == session::Codec::Av1) {
      av1::Picture pic;
      if (!av1::accessUnit(p, n, av1, &pic)) return false;
      if (isKey) *isKey = pic.keyframe;
      if (showFrame) *showFrame = pic.showFrame;
      return true;
    }
    if (kind == session::Codec::Vp9) {
      vp9::Picture pic;
      if (!vp9::accessUnit(p, n, vp9, &pic)) return false;
      if (isKey) *isKey = pic.keyframe;
      if (showFrame) *showFrame = pic.showFrame;
      return true;
    }
    return false;
  }

  uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, bool prepend, bool restart = false) const {
    return kind == session::Codec::Avc  ? avc::normalize(p, n, out, cap, avc, prepend)
         : kind == session::Codec::Hevc ? hevc::normalize(p, n, out, cap, hevc, prepend, restart)
         : kind == session::Codec::Av1  ? av1::normalize(p, n, out, cap, av1, prepend)
         : kind == session::Codec::Vp9  ? vp9::normalize(p, n, out, cap, vp9, prepend)
                                        : 0;
  }

  bool normalized(const uint8_t *p, uint32_t n, bool *isKey = nullptr) const {
    if (kind == session::Codec::Avc) {
      avc::Picture pic;
      if (!avc::normalized(p, n, avc, &pic)) return false;
      if (isKey) *isKey = pic.idr;
      return true;
    }
    if (kind == session::Codec::Hevc) {
      hevc::Picture pic;
      if (!hevc::normalized(p, n, hevc, &pic)) return false;
      if (isKey) *isKey = pic.irap;
      return true;
    }
    if (kind == session::Codec::Av1) {
      av1::Picture pic;
      if (!av1::normalized(p, n, av1, &pic)) return false;
      if (isKey) *isKey = pic.keyframe;
      return true;
    }
    if (kind == session::Codec::Vp9) {
      vp9::Picture pic;
      if (!vp9::normalized(p, n, vp9, &pic)) return false;
      if (isKey) *isKey = pic.keyframe;
      return true;
    }
    return false;
  }
};

} }
