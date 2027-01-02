// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 PianoVideo Contributors.
// Clean-room macOS 27.3 VideoToolbox paravirtualized decoder/encoder inventory and
// encoder wire helpers (bplist00 reader, Epba/Efds/sbuf/fragmented Eemt builders).
// Portable, header-only, no kernel headers, no floating-point instructions.
#pragma once
#include <stdint.h>
#include <string.h>
#include "PianoVideoVTWire.h"

namespace pianovideo {
namespace vtenc {

constexpr const char *kAvcEncoderId = "com.unixnu.pianovideo.encoder.avc";
constexpr const char *kHevcEncoderId = "com.unixnu.pianovideo.encoder.hevc";
constexpr const char *kAvcEncoderName = "PianoVideo native AVC encoder";
constexpr const char *kHevcEncoderName = "PianoVideo native HEVC encoder";
constexpr uint32_t kDecoderReplyBytes = 3072u;
constexpr uint32_t kEemtChunkLimit = 0x4000u; // 16 KiB paravirtualized queue fragment limit
constexpr uint32_t kMaxCfgBytes = 1024u;

inline void putLe32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
inline void putLe64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

// -----------------------------------------------------------------------------
// Inventory builders (protocol version 6)
// -----------------------------------------------------------------------------
inline void buildDecoderInventory(vtwire::Plist &p, bool av1Enabled, bool vp9Enabled,
                                  int outEntries[4], unsigned &outCount) {
  struct EntrySpec { const char *type0, *type1, *name, *id; bool enabled; };
  const EntrySpec specs[4] = {
    {"avc1", nullptr, "PianoVideo native AVC decoder", "com.unixnu.pianovideo.decoder.avc", true},
    {"hvc1", "hev1",  "PianoVideo native HEVC decoder", "com.unixnu.pianovideo.decoder.hevc", true},
    {"av01", nullptr, "PianoVideo native AV1 decoder", "com.unixnu.pianovideo.decoder.av1", av1Enabled},
    {"vp09", nullptr, "PianoVideo native VP9 decoder", "com.unixnu.pianovideo.decoder.vp9", vp9Enabled},
  };
  const int keys[5] = {
    p.string("VTCodecType"),
    p.string("CMClassImplementationName"),
    p.string("IsPreferredInternalPlugin"),
    p.string("VTRating"),
    p.string("CMClassImplementationID"),
  };
  outCount = 0;
  for (unsigned i = 0; i < 4; ++i) {
    if (!specs[i].enabled) continue;
    int types[2] = {p.string(specs[i].type0), specs[i].type1 ? p.string(specs[i].type1) : 0};
    const int values[5] = {
      p.array(types, specs[i].type1 ? 2u : 1u),
      p.string(specs[i].name),
      p.boolean(false),
      p.integer(400),
      p.string(specs[i].id),
    };
    outEntries[outCount++] = p.dict(keys, values, 5);
  }
}

// macOS 27.3 encs reply requires VTCodecType to be a 32-bit integer FourCC
// (not a string array as used by decs) and carries VTCodecName ("H.264"/"HEVC").
inline int buildEncoderInventoryEntry(vtwire::Plist &p, bool hevc) {
  const int keys[5] = {
    p.string("CMClassImplementationID"),
    p.string("CMClassImplementationName"),
    p.string("VTCodecName"),
    p.string("VTCodecType"),
    p.string("VTRating"),
  };
  const int values[5] = {
    p.string(hevc ? kHevcEncoderId : kAvcEncoderId),
    p.string(hevc ? kHevcEncoderName : kAvcEncoderName),
    p.string(hevc ? "HEVC" : "H.264"),
    p.integer(int64_t(vtwire::cc(hevc ? "hvc1" : "avc1"))),
    p.integer(400),
  };
  return p.dict(keys, values, 5);
}

// Match +enc by ,cid (bplist string) and/or ,cod (s32 FourCC).
// Rejects unknown IDs, unsupported codecs, or conflicting ,cid/,cod pairs.
inline bool matchEncOpenCodec(const uint8_t *m, uint32_t n, bool &outHevc, uint32_t &outFourcc) {
  using namespace vtwire;
  outHevc = false;
  outFourcc = 0;
  Param cidP, codP;
  const bool hasCid = param(m, n, cc(",cid"), cidP);
  const bool hasCod = param(m, n, cc(",cod"), codP);
  if (!hasCid && !hasCod) return false;

  bool cidHevc = false;
  if (hasCid) {
    char cid[96] = {};
    if (cidP.type != cc("=pls") || !plistString(cidP.value, cidP.size, cid, sizeof cid)) return false;
    if (!strcmp(cid, kAvcEncoderId)) cidHevc = false;
    else if (!strcmp(cid, kHevcEncoderId)) cidHevc = true;
    else return false;
  }

  int32_t cod = 0;
  bool codHevc = false;
  if (hasCod) {
    if (!paramS32(m, n, cc(",cod"), cod)) return false;
    const uint32_t fc = uint32_t(cod);
    if (fc == cc("avc1")) codHevc = false;
    else if (fc == cc("hvc1") || fc == cc("hev1")) codHevc = true;
    else return false;
  }

  if (hasCid && hasCod && cidHevc != codHevc) return false;
  outHevc = hasCid ? cidHevc : codHevc;
  outFourcc = hasCod ? uint32_t(cod) : (outHevc ? cc("hvc1") : cc("avc1"));
  return true;
}

// -----------------------------------------------------------------------------
// Pure-integer bplist00 reader (supports int, IEEE754 float/double, bool, dict)
// -----------------------------------------------------------------------------
inline bool ieee754ToInt64(uint64_t bits, bool isDouble, int64_t &out) {
  const bool neg = isDouble ? ((bits >> 63) != 0) : ((bits >> 31) != 0);
  const int32_t expRaw = isDouble ? int32_t((bits >> 52) & 0x7ffu) : int32_t((bits >> 23) & 0xffu);
  const int32_t bias = isDouble ? 1023 : 127;
  const uint32_t fracBits = isDouble ? 52u : 23u;
  const uint64_t fracMask = isDouble ? ((1ull << 52) - 1ull) : ((1ull << 23) - 1ull);
  const uint64_t frac = bits & fracMask;
  if (expRaw == (isDouble ? 0x7ff : 0xff)) return false; // NaN or Inf
  if (expRaw == 0) { out = 0; return true; }
  const int32_t exp = expRaw - bias;
  if (exp < 0) { out = 0; return true; }
  if (exp >= 62) return false;
  const uint64_t mant = (1ull << fracBits) | frac;
  const uint64_t mag = (uint32_t(exp) >= fracBits)
      ? (mant << (uint32_t(exp) - fracBits))
      : (mant >> (fracBits - uint32_t(exp)));
  out = neg ? -int64_t(mag) : int64_t(mag);
  return true;
}

struct BplistReader {
  const uint8_t *data = nullptr;
  uint32_t size = 0;
  uint32_t offsetSize = 0, refSize = 0;
  uint64_t numObjects = 0, topObject = 0, offsetTable = 0;
  bool valid = false;

  bool parse(const uint8_t *p, uint32_t n) {
    *this = BplistReader{};
    if (!p || n < 40 || memcmp(p, "bplist00", 8) != 0) return false;
    const uint8_t *t = p + n - 32;
    offsetSize = t[6];
    refSize = t[7];
    numObjects = vtwire::be64(t + 8);
    topObject = vtwire::be64(t + 16);
    offsetTable = vtwire::be64(t + 24);
    if (!offsetSize || offsetSize > 8 || !refSize || refSize > 8 || !numObjects ||
        topObject >= numObjects || offsetTable < 8 || offsetTable > n - 32 ||
        numObjects > (n - 32 - offsetTable) / offsetSize)
      return false;
    data = p;
    size = n;
    valid = true;
    return true;
  }

  bool objectOffset(uint64_t idx, uint64_t &off) const {
    if (!valid || idx >= numObjects) return false;
    const uint64_t base = offsetTable + idx * offsetSize;
    off = 0;
    for (uint32_t i = 0; i < offsetSize; ++i) off = (off << 8) | data[base + i];
    return off >= 8 && off < offsetTable;
  }

  bool readCount(uint64_t &at, uint8_t lowNibble, uint64_t &count) const {
    if (lowNibble < 0x0f) { count = lowNibble; return true; }
    if (at >= offsetTable) return false;
    const uint8_t m = data[at++];
    if ((m & 0xf0) != 0x10) return false;
    const uint32_t pow2 = m & 0x0f;
    if (pow2 > 3) return false;
    const uint32_t len = 1u << pow2;
    if (len > offsetTable - at) return false;
    count = 0;
    for (uint32_t i = 0; i < len; ++i) count = (count << 8) | data[at++];
    return true;
  }

  bool readRef(uint64_t pos, uint64_t &ref) const {
    if (pos > offsetTable || refSize > offsetTable - pos) return false;
    ref = 0;
    for (uint32_t i = 0; i < refSize; ++i) ref = (ref << 8) | data[pos + i];
    return ref < numObjects;
  }

  bool asBool(uint64_t idx, bool &out) const {
    uint64_t off = 0;
    if (!objectOffset(idx, off)) return false;
    if (data[off] == 0x08) { out = false; return true; }
    if (data[off] == 0x09) { out = true; return true; }
    return false;
  }

  bool asNumber(uint64_t idx, int64_t &out) const {
    uint64_t off = 0;
    if (!objectOffset(idx, off)) return false;
    const uint8_t m = data[off];
    if ((m & 0xf0) == 0x10) {
      const uint32_t pow2 = m & 0x0f;
      if (pow2 > 3) return false;
      const uint32_t len = 1u << pow2;
      if (off + 1 + len > offsetTable) return false;
      uint64_t u = 0;
      for (uint32_t i = 0; i < len; ++i) u = (u << 8) | data[off + 1 + i];
      out = int64_t(u);
      return true;
    }
    if (m == 0x22) {
      if (off + 5 > offsetTable) return false;
      return ieee754ToInt64(vtwire::be32(data + off + 1), false, out);
    }
    if (m == 0x23) {
      if (off + 9 > offsetTable) return false;
      return ieee754ToInt64(vtwire::be64(data + off + 1), true, out);
    }
    return false;
  }

  bool asString(uint64_t idx, char *out, uint32_t cap) const {
    uint64_t off = 0;
    if (!objectOffset(idx, off) || !out || !cap) return false;
    const uint8_t m = data[off];
    if ((m & 0xf0) != 0x50) return false;
    uint64_t at = off + 1, len = 0;
    if (!readCount(at, m & 0x0f, len)) return false;
    if (len > offsetTable - at || len >= cap) return false;
    memcpy(out, data + at, size_t(len));
    out[len] = '\0';
    return true;
  }

  template <class Fn>
  bool forEachDict(uint64_t idx, Fn &&fn) const {
    uint64_t off = 0;
    if (!objectOffset(idx, off)) return false;
    const uint8_t m = data[off];
    if ((m & 0xf0) != 0xd0) return false;
    uint64_t at = off + 1, count = 0;
    if (!readCount(at, m & 0x0f, count)) return false;
    if (count > 256u || count * 2u > (offsetTable - at) / refSize) return false;
    for (uint64_t i = 0; i < count; ++i) {
      uint64_t kRef = 0, vRef = 0;
      if (!readRef(at + i * refSize, kRef) || !readRef(at + (count + i) * refSize, vRef))
        return false;
      char key[96] = {};
      if (!asString(kRef, key, sizeof key)) continue;
      if (!fn(key, vRef)) return false;
    }
    return true;
  }
};

// Parse kVTEncodeFrameOptionKey_ForceKeyFrame ("EncoderForceKeyframe") from efrm's ,fpr bplist dict.
// Ref: erhai dev 8a9d8e9d (BSD-2-Clause-Patent).
// 待对照 muyu 实时 FDT/厂商模块核实: 确认 macOS 27.3 AirPlay/ScreenSharing 是否仅通过
// "EncoderForceKeyframe" 请求关键帧，以及 VPU30 对 kSyncFrameWithPrefixSeqHdr(2) 的响应。
inline bool parseForceKeyFrame(const uint8_t *m, uint32_t n) {
  using namespace vtwire;
  Param fprParam;
  if (!param(m, n, cc(",fpr"), fprParam) || fprParam.type != cc("=pls")) return false;
  BplistReader pv;
  if (!pv.parse(fprParam.value, fprParam.size)) return false;
  bool forceKey = false;
  pv.forEachDict(pv.topObject, [&](const char *k, uint64_t vr) {
    if (!strcmp(k, "EncoderForceKeyframe")) {
      bool b = false;
      if (pv.asBool(vr, b)) forceKey = b;
    }
    return true;
  });
  return forceKey;
}

inline bool readBplistNumber(const uint8_t *p, uint32_t n, int64_t &out) {
  BplistReader r;
  return r.parse(p, n) && r.asNumber(r.topObject, out);
}

// -----------------------------------------------------------------------------
// Epba / Efds / sbuf / fragmented Eemt builders
// -----------------------------------------------------------------------------
constexpr int kVtInvalidParam = -12902; // kVTParameterErr
constexpr int kVtBadState = -12903;     // kVTVideoEncoderNotAvailableNowErr / bad state
constexpr int kVtUnsupported = -12910;  // kVTPropertyNotSupportedErr

// Accept "AutoLevel" or any of the 13 H.265 Table A.8 level names (1.0 through 6.2).
// Ref: erhai cc27f7df (BSD-2-Clause-Patent).
inline bool isHevcTableA8Level(const char *p) {
  if (!p) return false;
  if (!strcmp(p, "AutoLevel")) return true;
  static const uint8_t kLevels[] = {10, 20, 21, 30, 31, 40, 41, 50, 51, 52, 60, 61, 62};
  for (const uint8_t l : kLevels) {
    if (p[0] == char('0' + l / 10) && p[1] == '_' && p[2] == char('0' + l % 10) && p[3] == '\0')
      return true;
  }
  return false;
}

inline bool isHevcMain10ProfileLevel(const char *s) {
  return s && strncmp(s, "HEVC_Main10_", 12) == 0 && isHevcTableA8Level(s + 12);
}
inline bool isHevcMain8ProfileLevel(const char *s) {
  return s && strncmp(s, "HEVC_Main_", 10) == 0 && isHevcTableA8Level(s + 10);
}

inline int applyEncProfileLevel(uint32_t codec, bool enc10Enabled, bool nativeStarted,
                                bool &tenBit, const char *sv) {
  if (!sv) return kVtInvalidParam;
  if (isHevcMain10ProfileLevel(sv)) {
    if (codec != 3u || !enc10Enabled) return kVtUnsupported;
    if (nativeStarted && !tenBit) return kVtBadState;
    tenBit = true;
    return 0;
  }
  if (isHevcMain8ProfileLevel(sv)) {
    if (nativeStarted && tenBit) return kVtBadState;
    tenBit = false;
    return 0;
  }
  if (codec != 3u && strncmp(sv, "H264_", 5) == 0) return 0;
  return kVtInvalidParam;
}

// Supported encoder properties dictionary for esup replies.
// VideoToolbox does not define a "String" PropertyType; omit PropertyType for ProfileLevel.
inline int buildEncSupportedProperties(vtwire::Plist &p) {
  const int k0 = p.string("PropertyType"), k1 = p.string("ReadWriteStatus");
  const int kk[2] = {k0, k1};
  const int vRO = p.string("ReadOnly"), vRW = p.string("ReadWrite");
  const int vBool[2] = {p.string("Boolean"), vRO};
  const int vInt[2] = {p.string("Number"), vRW};
  const int vBoolRW[2] = {p.string("Boolean"), vRW};
  const int vProfileRW = p.dict(&k1, &vRW, 1);
  const int n[7] = {
    p.string("UsingHardwareAcceleratedVideoEncoder"), p.string("AverageBitRate"),
    p.string("ExpectedFrameRate"), p.string("MaxKeyFrameInterval"), p.string("RealTime"),
    p.string("ProfileLevel"), p.string("EnableLowLatencyRateControl")
  };
  const int v[7] = {
    p.dict(kk, vBool, 2), p.dict(kk, vInt, 2), p.dict(kk, vInt, 2),
    p.dict(kk, vInt, 2), p.dict(kk, vBoolRW, 2), vProfileRW, p.dict(kk, vBoolRW, 2)
  };
  return p.dict(n, v, 7);
}

inline int buildEpbaAttributes(vtwire::Plist &p, uint32_t w, uint32_t h, bool tenBit = false,
                               bool allowMain10 = false) {
  // Codec setup precedes the ProfileLevel update. For capable HEVC sessions
  // include x420 in the initial pool negotiation while preserving NV12 order.
  const int formats[3] = {
    p.integer(int64_t(vtwire::cc("420v"))),
    p.integer(int64_t(vtwire::cc("420f"))),
    p.integer(int64_t(vtwire::cc("x420"))),
  };
  const int keys[5] = {
    p.string("Width"),
    p.string("Height"),
    p.string("PixelFormatType"),
    p.string("BytesPerRowAlignment"),
    p.string("IOSurfaceProperties"),
  };
  const int vals[5] = {
    p.integer(int64_t(w)),
    p.integer(int64_t(h)),
    tenBit ? p.array(formats + 2, 1) : p.array(formats, allowMain10 ? 3 : 2),
    p.integer(tenBit || allowMain10 ? 256 : 16),
    p.dict(nullptr, nullptr, 0),
  };
  return p.dict(keys, vals, 5);
}

// macOS 27.3 Efds carries ,ext (=pls) with FormatName + SampleDescriptionExtensionAtoms.
inline uint32_t buildEfdsMessage(vtwire::Plist &p, const uint8_t uuid[16], uint64_t reqId,
                                 uint32_t w, uint32_t h, bool hevc,
                                 const uint8_t *cfg, uint32_t cfgLen,
                                 uint8_t *out, uint32_t cap) {
  if (!cfg || !cfgLen || !out) return 0;
  const int cfgKey = p.string(hevc ? "hvcC" : "avcC");
  const int cfgVal = p.data(cfg, cfgLen);
  const int extAtoms = p.dict(&cfgKey, &cfgVal, 1);
  const int extKeys[2] = {p.string("FormatName"), p.string("SampleDescriptionExtensionAtoms")};
  const int extVals[2] = {p.string(hevc ? "HEVC" : "H.264"), extAtoms};
  const int extDict = p.dict(extKeys, extVals, 2);

  vtwire::Writer wr(out, cap);
  wr.header(vtwire::cc("Efds"), vtwire::FlagHostRequest, uuid, reqId);
  wr.s32(vtwire::cc(",cod"), int32_t(vtwire::cc(hevc ? "hvc1" : "avc1")));
  wr.s32(vtwire::cc(",wdt"), int32_t(w));
  wr.s32(vtwire::cc(",hgt"), int32_t(h));
  wr.plist(vtwire::cc(",ext"), p, extDict);
  return wr.ok() ? wr.size() : 0;
}

struct AtomWriter {
  uint8_t *buf = nullptr;
  uint32_t cap = 0, len = 0;
  bool good = true;

  void bytes(const void *src, uint32_t n) {
    if (!good || n > cap - len) { good = false; return; }
    if (n) memcpy(buf + len, src, n);
    len += n;
  }
  uint32_t begin(uint32_t type) {
    const uint32_t pos = len;
    uint8_t h[8] = {};
    vtwire::put32(h + 4, type);
    bytes(h, 8);
    return pos;
  }
  void end(uint32_t pos) {
    if (!good) return;
    vtwire::put32(buf + pos, len - pos);
  }
  void atom(uint32_t type, const void *payload, uint32_t n) {
    const uint32_t pos = begin(type);
    bytes(payload, n);
    end(pos);
  }
  void idxKey(uint16_t idx) {
    const uint8_t b[2] = {uint8_t(idx & 0xffu), uint8_t(idx >> 8)};
    atom(vtwire::cc("idxk"), b, 2);
  }
  void writeScalarBplistTrailer(uint32_t bpStart) {
    const uint32_t tblOff = len - bpStart;
    if (tblOff > 0xffffu) { good = false; return; }
    const uint8_t offEnt[2] = {0, 8};
    bytes(offEnt, 2);
    uint8_t tr[32] = {};
    tr[6] = 2; tr[7] = 1;
    vtwire::put64(tr + 8, 1);
    vtwire::put64(tr + 16, 0);
    vtwire::put64(tr + 24, tblOff);
    bytes(tr, 32);
  }
  void writeLenMarker(uint8_t hi, uint32_t n) {
    if (n < 15u) {
      const uint8_t m = uint8_t(hi | n);
      bytes(&m, 1);
    } else if (n < 256u) {
      const uint8_t m[3] = {uint8_t(hi | 0x0fu), 0x10u, uint8_t(n)};
      bytes(m, 3);
    } else if (n < 65536u) {
      const uint8_t m[4] = {uint8_t(hi | 0x0fu), 0x11u, uint8_t(n >> 8), uint8_t(n)};
      bytes(m, 4);
    } else {
      const uint8_t m[6] = {uint8_t(hi | 0x0fu), 0x12u,
                            uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
      bytes(m, 6);
    }
  }
  void boolAtom(uint32_t type, bool v) {
    const uint32_t s = begin(type);
    const uint32_t bp = len;
    bytes("bplist00", 8);
    const uint8_t b = v ? 0x09u : 0x08u;
    bytes(&b, 1);
    writeScalarBplistTrailer(bp);
    end(s);
  }
  void stringAtom(uint32_t type, const char *str) {
    const uint32_t slen = uint32_t(strlen(str));
    const uint32_t s = begin(type);
    const uint32_t bp = len;
    bytes("bplist00", 8);
    writeLenMarker(0x50u, slen);
    bytes(str, slen);
    writeScalarBplistTrailer(bp);
    end(s);
  }
  void dataAtom(uint32_t type, const uint8_t *src, uint32_t n) {
    const uint32_t s = begin(type);
    const uint32_t bp = len;
    bytes("bplist00", 8);
    writeLenMarker(0x40u, n);
    bytes(src, n);
    writeScalarBplistTrailer(bp);
    end(s);
  }
};

// Serialize a single encoded sample into macOS 27.3 paravirtualized =sbf (sbuf) wire format,
// including opts, stia (dur, pts, dts=pts), sdat, nsmp, ssiz, optional fdsc, and sary.
inline uint32_t buildSampleBufferV2(int64_t ptsVal, int32_t ptsScale,
                                    int64_t durVal, int32_t durScale,
                                    bool isKey, bool hevc, uint32_t w, uint32_t h,
                                    const uint8_t *cfg, uint32_t cfgLen,
                                    const uint8_t *avcc, uint32_t avccLen,
                                    uint8_t *out, uint32_t outCap) {
  if (!avcc || !avccLen || !out) return 0;
  AtomWriter aw{out, outCap, 0, true};
  const uint32_t sbuf = aw.begin(vtwire::cc("sbuf"));

  uint8_t pts[24] = {}, dur[24] = {};
  const int32_t effPtsScale = ptsScale > 0 ? ptsScale : 90000;
  putLe64(pts, uint64_t(ptsVal));
  putLe32(pts + 8, uint32_t(effPtsScale));
  putLe32(pts + 12, 1u);
  if (durScale > 0) {
    putLe64(dur, uint64_t(durVal));
    putLe32(dur + 8, uint32_t(durScale));
    putLe32(dur + 12, 1u);
  }
  uint8_t stia[72];
  memcpy(stia, dur, 24);
  memcpy(stia + 24, pts, 24);
  memcpy(stia + 48, pts, 24); // no B-frames: dts == pts

  aw.atom(vtwire::cc("opts"), pts, 24);
  aw.atom(vtwire::cc("stia"), stia, 72);
  aw.atom(vtwire::cc("sdat"), avcc, avccLen);
  uint8_t one[4], sz[4];
  putLe32(one, 1u);
  putLe32(sz, avccLen);
  aw.atom(vtwire::cc("nsmp"), one, 4);
  aw.atom(vtwire::cc("ssiz"), sz, 4);

  if (cfg && cfgLen) {
    const uint32_t fdsc = aw.begin(vtwire::cc("fdsc"));
    uint8_t mdia[4], codc[4], vdim[8];
    putLe32(mdia, vtwire::cc("vide"));
    putLe32(codc, vtwire::cc(hevc ? "hvc1" : "avc1"));
    putLe32(vdim, w);
    putLe32(vdim + 4, h);
    aw.atom(vtwire::cc("mdia"), mdia, 4);
    aw.atom(vtwire::cc("vdim"), vdim, 8);
    aw.atom(vtwire::cc("codc"), codc, 4);

    const uint32_t extn = aw.begin(vtwire::cc("extn"));
    const uint32_t dict = aw.begin(vtwire::cc("dict"));
    {
      const uint32_t kv = aw.begin(vtwire::cc("keyv"));
      aw.idxKey(49); // SampleDescriptionExtensionAtoms
      const uint32_t idict = aw.begin(vtwire::cc("dict"));
      const uint32_t ikv = aw.begin(vtwire::cc("keyv"));
      aw.idxKey(hevc ? 112 : 105); // hvcC / avcC
      aw.dataAtom(vtwire::cc("datv"), cfg, cfgLen);
      aw.end(ikv);
      aw.end(idict);
      aw.end(kv);
    }
    {
      const uint32_t kv = aw.begin(vtwire::cc("keyv"));
      aw.idxKey(52); // FormatName
      aw.stringAtom(vtwire::cc("strk"), hevc ? "HEVC" : "H.264");
      aw.end(kv);
    }
    aw.end(dict);
    aw.end(extn);
    aw.end(fdsc);
  }

  {
    const uint32_t sary = aw.begin(vtwire::cc("sary"));
    const uint32_t aray = aw.begin(vtwire::cc("aray"));
    const uint32_t dict = aw.begin(vtwire::cc("dict"));
    auto addFlag = [&](uint16_t idx, bool val) {
      const uint32_t kv = aw.begin(vtwire::cc("keyv"));
      aw.idxKey(idx);
      aw.boolAtom(vtwire::cc("bulv"), val);
      aw.end(kv);
    };
    if (isKey) {
      addFlag(4, false); // DependsOnOthers = false
    } else {
      addFlag(0, true);  // NotSync = true
      addFlag(4, true);  // DependsOnOthers = true
    }
    aw.end(dict);
    aw.end(aray);
    aw.end(sary);
  }

  aw.end(sbuf);
  return aw.good ? aw.len : 0;
}

// Emit Eemt fragmented into <= 16 KiB chunks matching macOS 27.3 transport framing.
// Non-final chunks: flags=FlagFragment (0x10), req=0. Final chunk: flags=FlagHostRequest (2), req=reqId.
template <class SendChunkFn>
inline bool emitEemtFragmented(const uint8_t uuid[16], uint64_t reqId, int64_t frameToken,
                               int32_t err, uint32_t encodeFlags,
                               const uint8_t *sbuf, uint32_t sbufLen,
                               uint8_t chunkBuf[kEemtChunkLimit], SendChunkFn &&sendChunk) {
  if (!sbuf || !sbufLen) {
    vtwire::Writer w(chunkBuf, kEemtChunkLimit);
    w.header(vtwire::cc("Eemt"), vtwire::FlagHostRequest, uuid, reqId);
    w.s64(vtwire::cc(",frm"), frameToken);
    w.s32(vtwire::cc(",err"), err);
    w.u32(vtwire::cc(",efl"), encodeFlags);
    return w.ok() && sendChunk(chunkBuf, w.size(), true);
  }

  // First chunk overhead: 48(vtpv) + 24(,frm) + 20(,err) + 20(,efl) + 16(,sbf header) = 128 B
  const uint32_t firstMax = kEemtChunkLimit - (vtwire::HeaderBytes + 24u + 20u + 20u + 16u);
  const uint32_t contMax = kEemtChunkLimit - (vtwire::HeaderBytes + 16u);
  uint32_t off = 0;
  bool first = true;
  while (off < sbufLen) {
    const uint32_t maxSlice = first ? firstMax : contMax;
    const uint32_t rem = sbufLen - off;
    const uint32_t slice = rem < maxSlice ? rem : maxSlice;
    const bool finalChunk = (off + slice) == sbufLen;
    vtwire::Writer w(chunkBuf, kEemtChunkLimit);
    w.header(vtwire::cc("Eemt"),
             finalChunk ? vtwire::FlagHostRequest : vtwire::FlagFragment,
             uuid, finalChunk ? reqId : 0u);
    if (first) {
      w.s64(vtwire::cc(",frm"), frameToken);
      w.s32(vtwire::cc(",err"), err);
      w.u32(vtwire::cc(",efl"), encodeFlags);
    }
    w.rawParam(vtwire::cc(",sbf"), vtwire::cc("=sbf"), sbuf + off, slice);
    if (!w.ok() || !sendChunk(chunkBuf, w.size(), finalChunk)) return false;
    off += slice;
    first = false;
  }
  return true;
}

} // namespace vtenc
} // namespace pianovideo
