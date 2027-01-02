// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// V5a qualification contract, deliberately narrower than general AVC decoding.
#pragma once
#include "PianoVideoVTWire.h"
#include "PianoVideoNative.h"
#include "../VideoFixture.h"
#include "PianoVideoCodec.h"
namespace pianovideo { namespace vtcontract {
constexpr uint32_t kMaxAuBytes = 12u << 20;
// Bound snapshots independently of the native AU limit. Rejected frames still
// need completion; a dfrm error reply alone does not retire a VT frame.
constexpr uint32_t kMaxMessageBytes = 16u << 20;
// Host->guest IOSharedDataQueue capacity (8 MiB) so 4K IDR keyframes are never silently dropped.
constexpr uint32_t kReplyQueueBytes = 8u * 1024u * 1024u;
constexpr uint32_t kMaxEncReplyMsgBytes = kReplyQueueBytes - 4096u;
constexpr uint32_t kDefaultEncAvccBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxEncSampleBytes = 6u * 1024u * 1024u;
constexpr uint32_t kEncSbfOverheadBytes = 512u;
constexpr uint32_t kEncMsgOverheadBytes = 192u;
constexpr bool encReplyFitsQueue(uint32_t msgBytes, uint32_t queueBytes = kReplyQueueBytes) {
  return msgBytes > 0u && msgBytes + 4096u <= queueBytes;
}
constexpr uint32_t kMaxSurfaceBytes = 128u << 20; // bounded task wiring up to 8K 8-bit/10-bit
// HEIC tile sessions (dsts / TDsr): canvas up to 8K P010 and tile-start reply buffer (>= 1256 B, fixing -12904).
constexpr uint32_t kMaxCanvasSide = 7680u, kMaxCanvasBytes = 256u << 20;
constexpr uint32_t kMinTileSide = 64u;
constexpr uint32_t kTileStartBytes = 2048u;
struct Placement { uint32_t x = 0, y = 0, width = 0, height = 0, dx = 0, dy = 0; };
constexpr uint32_t kParameterBytes = 35; // start4+SPS22+start4+PPS5

// TDsr's ,cba: the canvas the host writes a tile into is the decoder's own output format.
inline int canvasAttributes(vtwire::Plist &p, uint32_t pixelFormat) {
  const int fmt = p.integer(int(pixelFormat));
  const int keys[] = {p.string("PixelFormatType"), p.string("IOSurfaceProperties")};
  const int values[] = {p.array(&fmt, 1), p.dict(nullptr, nullptr, 0)};
  return p.dict(keys, values, 2);
}
// TDsr's ,tdr (kVTTileDecoderRequirement_*): tiles decoded at even 4:2:0 offsets into a canvas within kMaxCanvasSide.
inline int tileRequirements(vtwire::Plist &p, uint32_t maxWidth = kMaxCanvasSide, uint32_t maxHeight = kMaxCanvasSide) {
  const int keys[] = {p.string("TileWidthPixelAlignment"), p.string("TileHeightPixelAlignment"), p.string("TileByteAlignment"),
                      p.string("MinimumTileWidth"), p.string("MinimumTileHeight"), p.string("MaximumTileWidth"),
                      p.string("MaximumTileHeight"), p.string("MinimumDecodableWidth"), p.string("MinimumDecodableHeight"),
                      p.string("DecoderCanClipEdges"), p.string("MaximumCanvasWidth"), p.string("MaximumCanvasHeight"),
                      p.string("MaximumCanvasRowBytes")};
  const int values[] = {p.integer(2), p.integer(2), p.integer(1), p.integer(kMinTileSide), p.integer(kMinTileSide),
                        p.integer(maxWidth), p.integer(maxHeight), p.integer(kMinTileSide), p.integer(kMinTileSide),
                        p.boolean(true), p.integer(kMaxCanvasSide), p.integer(kMaxCanvasSide), p.integer(kMaxCanvasSide * 2u)};
  return p.dict(keys, values, sizeof(keys) / sizeof(keys[0]));
}
inline bool tileStart(vtwire::Writer &w, const uint8_t *uuid, uint32_t pixelFormat,
                      uint32_t maxWidth, uint32_t maxHeight, vtwire::Plist &p) {
  const int cba = canvasAttributes(p, pixelFormat), tdr = tileRequirements(p, maxWidth, maxHeight);
  w.header(vtwire::cc("TDsr"), 0, uuid, 0);
  w.plist(vtwire::cc(",cba"), p, cba);
  w.plist(vtwire::cc(",tdr"), p, tdr);
  return w.ok();
}
inline bool atoms(const uint8_t *p, uint32_t n) {
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a;
  unsigned count = 0;
  while (at != end) if (++count > 128 || !vtwire::next(at, end, a)) return false;
  return true;
}
inline bool unique(const uint8_t *p, uint32_t n, uint32_t type, vtwire::Atom &result) {
  if (!atoms(p, n)) return false;
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a; bool found = false;
  while (vtwire::next(at, end, a)) if (a.type == type) {
    if (found) return false;
    found = true; result = a;
  }
  return found;
}
inline bool message(const uint8_t *p, uint32_t n) {
  if (!p || n < vtwire::HeaderBytes || n > kMaxMessageBytes || !atoms(p, n)) return false;
  const uint8_t *at = p + vtwire::HeaderBytes, *end = p + n;
  vtwire::Atom a;
  while (vtwire::next(at, end, a)) {
    if (a.type != vtwire::cc("para") || a.size < 8) return false;
    const uint8_t *q = p + vtwire::HeaderBytes;
    vtwire::Atom b;
    while (q < at - a.size - 8 && vtwire::next(q, end, b))
      if (vtwire::be32(b.body) == vtwire::be32(a.body)) return false;
  }
  return true;
}
// Read only the bounded slice-header prefix needed for the supported progressive
// Baseline SPS (POC type2). Emulation prevention is skipped without an extra copy.
struct Bits {
  const uint8_t *p; uint32_t n, byte = 0, bit = 0, zeros = 0; bool good = true;
  uint32_t read(unsigned count) {
    uint32_t v = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (!bit && byte < n && zeros >= 2 && p[byte] == 3) { ++byte; zeros = 0; }
      if (byte >= n) { good = false; return 0; }
      v = (v << 1) | ((p[byte] >> (7-bit)) & 1);
      if (++bit == 8) { zeros = p[byte] ? 0 : zeros + 1; ++byte; bit = 0; }
    }
    return v;
  }
  uint32_t ue() {
    unsigned leading = 0;
    while (good && !read(1)) if (++leading > 20) { good = false; return 0; }
    return good ? ((1u << leading) - 1 + read(leading)) : 0;
  }
};
inline bool idr(const uint8_t *p, uint32_t n) {
  if (!p || n < 4 || n > kMaxAuBytes - kParameterBytes - 4 || p[0] != 0x65) return false;
  Bits b{p + 1, n - 1};
  const uint32_t first = b.ue(), slice = b.ue(), pps = b.ue();
  const uint32_t frame = b.read(4), id = b.ue();
  // No P/B slices or multiple slices/pictures; one IDR starts the only AU.
  return b.good && first == 0 && (slice == 2 || slice == 7) && pps == 0 && frame == 0 && id <= 65535;
}
inline bool sample(const uint8_t *p, uint32_t n) {
  return p && n >= 8 && n <= kMaxAuBytes - kParameterBytes && vtwire::be32(p) == n - 4 && idr(p + 4, n - 4);
}
inline bool normalizedAu(const uint8_t *p, uint32_t n) {
  if (!p || n < kParameterBytes + 8 || n > kMaxAuBytes || memcmp(p, session::kAccessUnit, kParameterBytes)) return false;
  const uint8_t start[4] = {0, 0, 0, 1};
  if (memcmp(p + kParameterBytes, start, 4) || !idr(p + kParameterBytes + 4, n - kParameterBytes - 4)) return false;
  // Another Annex-B start code is a second slice/AU or unsupported NAL. Reject
  // forbidden raw 00 00 {00,01,02}; emulation-prevented fixture passes.
  for (uint32_t i = kParameterBytes + 5; i + 2 < n; ++i)
    if (!p[i] && !p[i+1] && p[i+2] < 3) return false;
  return true;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap) {
  if (!sample(p, n) || !out || cap < n + kParameterBytes) return 0;
  memcpy(out, session::kAccessUnit, kParameterBytes);
  vtwire::put32(out + kParameterBytes, 1);
  memcpy(out + kParameterBytes + 4, p + 4, n - 4);
  const uint32_t bytes = n + kParameterBytes;
  return normalizedAu(out, bytes) ? bytes : 0;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const codec::Config &cfg, bool prepend, bool restart = false) {
  return cfg.normalize(p,n,out,cap,prepend,restart);
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const avc::Config &cfg, bool prepend) {
  return avc::normalize(p,n,out,cap,cfg,prepend);
}
// Target version6 indexed keys are stable table positions, confirmed in the
// decoded 27.3 initializer: SampleDescriptionExtensionAtoms=49 (0x1972d1cd8),
// avcC=105 and sinf=109 (0x1972d2038; constant strings 0x19735aff4).
inline bool dictionaryEntry(const uint8_t *p, uint32_t n, uint16_t index, const char *name, vtwire::Atom &out, bool *present = nullptr) {
  if (!atoms(p,n)) return false;
  const uint8_t *at=p,*end=p+n; vtwire::Atom item; bool found=false;
  while (vtwire::next(at,end,item)) {
    if (item.type != vtwire::cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size;vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    bool match=false;
    if (key.type==vtwire::cc("idxk")) {
      if (key.size!=2) return false;
      match = index != 0xffffu && (uint32_t(key.body[0])|(uint32_t(key.body[1])<<8))==index;
    } else if (key.type==vtwire::cc("strk")) {
      char text[128];
      if (vtwire::plistString(key.body,key.size,text,sizeof text)) {
        match=!strcmp(text,name);
      } else {
        uint32_t len = key.size;
        if (len && !key.body[len - 1]) --len;
        if (len && len < sizeof text && !memchr(key.body, 0, len))
          match = (strlen(name) == len && !memcmp(key.body, name, len));
      }
    } else return false;
    if (match) { if(present)*present=true;if(found)return false;found=true;out=value; }
  }
  return found;
}
inline bool plistData(const uint8_t *p,uint32_t n,const uint8_t *&bytes,uint32_t &count) {
  if (!p || n<41 || memcmp(p,"bplist00",8))return false;
  const uint8_t *t=p+n-32;const unsigned os=t[6];
  if (!os || os>8 || t[7]!=1 || vtwire::be64(t+8)!=1 || vtwire::be64(t+16)!=0)return false;
  const uint64_t table=vtwire::be64(t+24);if(table<9 || table>n-32 || os>n-32-table)return false;
  uint64_t at=0;for(unsigned i=0;i<os;++i)at=(at<<8)|p[table+i];
  if(at<8 || at>=table || (p[at]&0xf0)!=0x40)return false;
  uint64_t length=p[at++]&15;
  if(length==15){if(at>=table || (p[at]&0xf0)!=0x10 || (p[at]&15)>3)return false;
    const unsigned size=1u<<(p[at++]&15);if(size>table-at)return false;
    length=0;for(unsigned i=0;i<size;++i)length=(length<<8)|p[at++];
  }
  if(length>UINT32_MAX || length!=table-at)return false;
  bytes=p+at;count=uint32_t(length);return true;
}
struct ScratchGuard {
  codec::Config *p = nullptr;
  bool own = false;
  ~ScratchGuard() { if (own) delete p; }
};
// The size of an H.264 or HEVC picture is the parameter sets', whatever the container says (e.g. 1080 vs 1088);
// for VP9 and AV1, whose configuration carries no size, the container's vdim decides.
inline bool sampleFormat(const vtwire::Atom &fdsc,const codec::Config &cfg,codec::Config *scratch=nullptr) {
  using namespace vtwire; Atom media,codec,dimensions,extensions,dictionary,description,configuration;
  auto le32=[](const uint8_t *p){uint32_t v;memcpy(&v,p,4);return v;};
  if (!unique(fdsc.body,fdsc.size,cc("mdia"),media) || media.size!=4 || le32(media.body)!=cc("vide") ||
      !unique(fdsc.body,fdsc.size,cc("codc"),codec) || codec.size!=4 ||
      !unique(fdsc.body,fdsc.size,cc("vdim"),dimensions) || dimensions.size!=8 ||
      !unique(fdsc.body,fdsc.size,cc("extn"),extensions) || !unique(extensions.body,extensions.size,cc("dict"),dictionary))return false;
  const uint32_t width=le32(dimensions.body), height=le32(dimensions.body+4);
  const uint32_t fourcc=le32(codec.body);
  const bool codecMatch=(cfg.kind==session::Codec::Avc && fourcc==cc("avc1")) ||
                        (cfg.kind==session::Codec::Hevc && (fourcc==cc("hvc1") || fourcc==cc("hev1"))) ||
                        (cfg.kind==session::Codec::Av1 && fourcc==cc("av01")) ||
                        (cfg.kind==session::Codec::Vp9 && fourcc==cc("vp09"));
  if (!codecMatch) return false;
  Atom protection; bool protectedData=false;
  dictionaryEntry(dictionary.body,dictionary.size,101,"CommonEncryptionProtected",protection,&protectedData);
  dictionaryEntry(dictionary.body,dictionary.size,102,"CommonEncryptionTrackEncryptionBox",protection,&protectedData);
  dictionaryEntry(dictionary.body,dictionary.size,103,"CommonEncryptionOriginalFormat",protection,&protectedData);
  if (protectedData || !dictionaryEntry(dictionary.body,dictionary.size,49,"SampleDescriptionExtensionAtoms",description) || description.type!=cc("dict"))return false;
  dictionaryEntry(description.body,description.size,109,"sinf",protection,&protectedData);
  if (protectedData) return false;
  const uint16_t extIdx=(cfg.kind==session::Codec::Avc)?105:0xffff;
  const char *extName=(cfg.kind==session::Codec::Avc)?"avcC":(cfg.kind==session::Codec::Hevc)?"hvcC":(cfg.kind==session::Codec::Av1)?"av1C":"vpcC";
  ScratchGuard guard{scratch?scratch:new codec::Config(),!scratch};
  codec::Config *incoming=guard.p;
  if (!incoming) return false;
  auto parseConfig=[&](const uint8_t *p, uint32_t n) -> bool {
    incoming->clear();
    if (cfg.kind==session::Codec::Avc) { if (!avc::config(p,n,incoming->avc)) return false; incoming->syncAvcInPlace(); }
    else if (cfg.kind==session::Codec::Hevc) { if (!hevc::config(p,n,incoming->hevc)) return false; incoming->syncHevcInPlace(); }
    else if (cfg.kind==session::Codec::Av1) { if (!av1::config(p,n,width,height,incoming->av1)) return false; incoming->syncAv1InPlace(); }
    else if (cfg.kind==session::Codec::Vp9) { if (!vp9::config(p,n,width,height,incoming->vp9)) return false; incoming->syncVp9InPlace(); }
    else return false;
    return true;
  };
  if (dictionaryEntry(description.body,description.size,extIdx,extName,configuration)) {
    if (configuration.type!=cc("datv")) return false;
    const uint8_t *p=nullptr; uint32_t n=0;
    if (!plistData(configuration.body,configuration.size,p,n)) return false;
    if (!parseConfig(p,n)) return false;
    return cfg.same(*incoming);
  }
  if (cfg.kind==session::Codec::Avc) return false;
  // CoreMedia serializes SampleDescriptionExtensionAtoms keys as numeric idxk table indices.
  if (!atoms(description.body,description.size)) return false;
  const uint8_t *at=description.body,*end=description.body+description.size;
  vtwire::Atom item; unsigned matched=0;
  while (vtwire::next(at,end,item)) {
    if (item.type!=cc("keyv") || !atoms(item.body,item.size)) return false;
    const uint8_t *q=item.body,*e=q+item.size; vtwire::Atom key,value;
    if (!vtwire::next(q,e,key) || !vtwire::next(q,e,value) || q!=e) return false;
    if (key.type!=cc("idxk") || key.size!=2 || value.type!=cc("datv")) continue;
    const uint16_t idx=uint16_t(uint16_t(key.body[0])|(uint16_t(key.body[1])<<8));
    if (idx==105 || idx==109) continue;
    const uint8_t *p=nullptr; uint32_t n=0;
    if (!plistData(value.body,value.size,p,n)) continue;
    if (!parseConfig(p,n)) continue;
    if (!cfg.same(*incoming)) return false;
    ++matched;
  }
  return matched==1;
}
inline bool sampleFormat(const vtwire::Atom &fdsc,const avc::Config &cfg) {
  ScratchGuard guard{new codec::Config(),true};
  if (!guard.p) return false;
  guard.p->clear(); guard.p->avc=cfg; guard.p->syncAvcInPlace();
  return sampleFormat(fdsc,*guard.p);
}
struct InputReport {
  int64_t token = 0;
  int64_t durVal = 0;
  int32_t durScale = 0;
  bool hasToken = false, transportReject = false, isKey = false, isHevc = false, restart = false, showFrame = true;
  bool hasFop = false, sizesPresent = false, timingPresent = false;
  uint32_t flags = 0;
  avc::Picture picture;
  hevc::Picture hevcPicture;
  uint32_t parameterType = 0, bytes = 0;
  const uint8_t *data = nullptr;
  Placement at;
  uint8_t canvas[16] = {};
  const char *decision = "frame-parameter";
};

// Validate IOSurface::getAllocOffset() + getAllocSize() against IOMemoryDescriptor::getLength() without u64 wrap.
// Ref: erhai vt/Sm8750VideoVTCallerSurface.h:129 (BSD-2-Clause-Patent).
inline bool validateAllocOffset(uint64_t allocOffset, uint64_t allocSize, uint64_t memLen, uint64_t &effectiveSize) {
  effectiveSize = 0;
  if (!memLen || allocOffset > memLen) return false;
  const uint64_t avail = memLen - allocOffset;
  if (!allocSize || allocSize > avail) return false;
  effectiveSize = allocSize;
  return true;
}

// H.265 Table A.8 level name parser (13 levels 1.0..6.2 + AutoLevel, ref: erhai cc27f7df).
// Low-latency VideoToolbox rate control names every level (e.g. HEVC_Main10_3_0); refusing any
// valid level caused 10-bit sessions to fall back to 8-bit.
constexpr uint32_t kHevcAutoLevel = 0xffffffffu;
constexpr uint8_t kHevcTableA8LevelCodes[13] = {10, 20, 21, 30, 31, 40, 41, 50, 51, 52, 60, 61, 62};

inline uint32_t hevcHfiLevelFromIdc(uint32_t levelIdc) {
  for (uint32_t i = 0; i < 13u; ++i) {
    if (uint32_t(kHevcTableA8LevelCodes[i]) * 3u == levelIdc) return i;
  }
  return 8u; // Level 5.1 fallback when unspecified
}

struct HevcProfileLevel {
  uint32_t profile = 0;  // 1 = Main (8-bit), 2 = Main10 (10-bit)
  uint32_t levelIdc = 0; // general_level_idc (30..186) or 0 for AutoLevel
  uint32_t hfiLevel = kHevcAutoLevel; // 0..12 or kHevcAutoLevel
};

inline bool parseHevcProfileLevel(const char *name, HevcProfileLevel &out) {
  out = HevcProfileLevel{};
  if (!name || strncmp(name, "HEVC_", 5) != 0) return false;
  const char *p = name + 5;
  if (strncmp(p, "Main_", 5) == 0) {
    out.profile = 1u;
    p += 5;
  } else if (strncmp(p, "Main10_", 7) == 0) {
    out.profile = 2u;
    p += 7;
  } else {
    return false;
  }
  if (!strcmp(p, "AutoLevel")) {
    out.levelIdc = 0u;
    out.hfiLevel = kHevcAutoLevel;
    return true;
  }
  for (uint32_t i = 0; i < 13u; ++i) {
    const uint8_t l = kHevcTableA8LevelCodes[i];
    if (p[0] == char('0' + l / 10) && p[1] == '_' && p[2] == char('0' + l % 10) && p[3] == '\0') {
      out.levelIdc = uint32_t(l) * 3u;
      out.hfiLevel = i;
      return true;
    }
  }
  return false;
}

// Protocol v6 dcap reply dictionary (ref: erhai Sm8750VideoVTContract.h:23-38, BSD-2-Clause-Patent).
// Uses only SM8635-verified codec profiles and levels matching PianoVideo{AVC,HEVC,AV1,VP9}.h.
inline int decoderCapabilities(vtwire::Plist &p, uint32_t fourcc, bool hevc10Enabled, bool av1Enabled, bool vp9Enabled) {
  using namespace vtwire;
  uint32_t profiles[3] = {};
  const char *profileStrs[3] = {};
  unsigned count = 0;
  uint32_t maxLevel = 0;
  if (fourcc == cc("avc1")) {
    profiles[0] = 66u; profiles[1] = 77u; profiles[2] = 100u;
    profileStrs[0] = "66"; profileStrs[1] = "77"; profileStrs[2] = "100";
    count = 3u; maxLevel = 62u;
  } else if (fourcc == cc("hvc1") || fourcc == cc("hev1")) {
    profiles[0] = 1u; profileStrs[0] = "1"; count = 1u;
    if (hevc10Enabled) { profiles[count] = 2u; profileStrs[count] = "2"; ++count; }
    profiles[count] = 3u; profileStrs[count] = "3"; ++count;
    maxLevel = 186u;
  } else if (fourcc == cc("vp09")) {
    if (!vp9Enabled) return -1;
    profiles[0] = 0u; profiles[1] = 2u;
    profileStrs[0] = "0"; profileStrs[1] = "2";
    count = 2u; maxLevel = 52u;
  } else if (fourcc == cc("av01")) {
    if (!av1Enabled) return -1;
    profiles[0] = 0u; profileStrs[0] = "0";
    count = 1u; maxLevel = 15u;
  } else {
    return -1;
  }
  const int keys[3] = {p.string("VTIsHardwareAccelerated"), p.string("VTMaxDecodeLevel"), p.string("VTMaxPlaybackLevel")};
  const int vals[3] = {p.boolean(true), p.integer(int64_t(maxLevel)), p.integer(int64_t(maxLevel))};
  const int support = p.dict(keys, vals, 3);
  int profVals[3] = {}, perKeys[3] = {}, perVals[3] = {};
  for (unsigned i = 0; i < count; ++i) {
    profVals[i] = p.integer(int64_t(profiles[i]));
    perKeys[i] = p.string(profileStrs[i]);
    perVals[i] = support;
  }
  const int rootKeys[2] = {p.string("VTSupportedProfiles"), p.string("VTPerProfileSupport")};
  const int rootVals[2] = {p.array(profVals, count), p.dict(perKeys, perVals, count)};
  return p.dict(rootKeys, rootVals, 2);
}
inline bool paramPair(const uint8_t *m, uint32_t n, uint32_t key, uint32_t type, uint32_t &a, uint32_t &b) {
  vtwire::Param p;
  if (!vtwire::param(m, n, key, p) || p.type != type || p.size != 8 || (p.value[0] & 0x80u) || (p.value[4] & 0x80u)) return false;
  a = vtwire::be32(p.value); b = vtwire::be32(p.value + 4);
  return true;
}
inline uint32_t completionInfo(uint32_t flags, bool hasImage, int error) {
  const bool sync = !(flags & 1u);
  return (sync ? 0u : 1u) | ((!hasImage || error) ? 2u : 0u);
}
inline bool inputRequest(const uint8_t *m, uint32_t n, InputReport &r, const codec::Config *cfg = nullptr, codec::Config *scratch = nullptr, bool tile = false) {
  r = InputReport{};
  const uint32_t tokenKey = tile ? vtwire::cc(",til") : vtwire::cc(",frm");
  if (!message(m,n) || !(r.hasToken = vtwire::paramS64(m,n,tokenKey,r.token))) return false;
  vtwire::Param p; vtwire::Atom sbuf,sdat;
  if (cfg) {
    if (!vtwire::param(m,n,tokenKey,p) || p.type != vtwire::cc("=s64") || p.size != 8) { r.transportReject = true; return false; }
    if (tile) {
      r.decision = "tile-placement";
      if (!paramPair(m,n,vtwire::cc(",tco"),vtwire::cc("=32p"),r.at.x,r.at.y) ||
          !paramPair(m,n,vtwire::cc(",tcd"),vtwire::cc("=32s"),r.at.width,r.at.height) ||
          !paramPair(m,n,vtwire::cc(",opb"),vtwire::cc("=32p"),r.at.dx,r.at.dy) ||
          !vtwire::param(m,n,vtwire::cc(",uui"),p) || p.type != vtwire::cc("=uui") || p.size != 16 ||
          !r.at.width || !r.at.height || ((r.at.x | r.at.y | r.at.dx | r.at.dy) & 1u) ||
          r.at.x > cfg->width || r.at.width > cfg->width - r.at.x ||
          r.at.y > cfg->height || r.at.height > cfg->height - r.at.y) return false;
      memcpy(r.canvas, p.value, 16);
    }
    r.decision = "decode-flags";
    if (vtwire::param(m,n,vtwire::cc(",dfl"),p)) {
      if ((p.type != vtwire::cc("=u32") && p.type != vtwire::cc("=s32")) || p.size != 4) { r.transportReject = true; return false; }
      r.flags = vtwire::be32(p.value);
    } else if (!tile) {
      r.transportReject = true; return false;
    }
    r.hasFop = vtwire::param(m,n,vtwire::cc(",fop"),p);
  }
  r.decision = "sample-parameter";
  if (!vtwire::param(m,n,vtwire::cc(",sbf"),p)) return false;
  r.parameterType = p.type;
  if (p.type != vtwire::cc("=sbf")) return false;
  r.decision = "sbuf-layout";
  if (!unique(p.value,p.size,vtwire::cc("sbuf"),sbuf)) return false;
  r.decision = "sdat-layout";
  if (!unique(sbuf.body,sbuf.size,vtwire::cc("sdat"),sdat)) return false;
  r.data = sdat.body; r.bytes = sdat.size; r.decision = "sample-not-qualified";
  if (cfg) {
    r.decision = "sample-metadata";
    vtwire::Atom number, sizes, timing, outputPts, protectedAtom;
    auto le32 = [](const uint8_t *q) { uint32_t v; memcpy(&v,q,4); return v; };
    // Payloads here are memory blocks in the target serializer, unlike BE atoms
    // and PV scalar parameters (decoded 27.3 AppendNumSamples/SizeArray).
    if (!unique(sbuf.body,sbuf.size,vtwire::cc("nsmp"),number) || number.size != 4 || le32(number.body) != 1) return false;
    r.sizesPresent = unique(sbuf.body,sbuf.size,vtwire::cc("ssiz"),sizes);
    if (r.sizesPresent && (sizes.size != 4 || le32(sizes.body) != r.bytes)) return false;
    auto finiteTime = [&](const uint8_t *q, bool required) {
      const uint32_t scale = le32(q+8), flags = le32(q+12);
      if (!required && flags == 0) return true; // explicitly invalid DTS is legal
      return (flags & 1) && !(flags & ~3u) && scale && scale <= 0x7fffffffu;
    };
    r.timingPresent = unique(sbuf.body,sbuf.size,vtwire::cc("stia"),timing);
    if (r.timingPresent) {
      if (timing.size != 72) return false;
      if (!finiteTime(timing.body,false) || !finiteTime(timing.body+24,true) || !finiteTime(timing.body+48,false)) return false;
      const uint32_t dflags = le32(timing.body + 12);
      if (dflags & 1u) {
        int64_t dv = 0;
        memcpy(&dv, timing.body, 8);
        r.durVal = dv;
        r.durScale = int32_t(le32(timing.body + 8));
      }
    }
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("opts"),outputPts) &&
        (!unique(sbuf.body,sbuf.size,vtwire::cc("opts"),outputPts) || outputPts.size != 24 || !finiteTime(outputPts.body,true))) return false;
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("crpt"),protectedAtom) ||
        vtwire::find(sbuf.body,sbuf.size,vtwire::cc("kdcr"),protectedAtom)) return false;
    r.decision = "sample-format-change";
    vtwire::Atom fdsc;
    if (vtwire::find(sbuf.body,sbuf.size,vtwire::cc("fdsc"),fdsc) &&
        (!unique(sbuf.body,sbuf.size,vtwire::cc("fdsc"),fdsc) || !sampleFormat(fdsc,*cfg,scratch)))return false;
    // kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding (known key 10): true boolean bplist has object byte 9.
    vtwire::Atom satt, keys, reset;
    r.restart = vtwire::find(sbuf.body,sbuf.size,vtwire::cc("satt"),satt) &&
                vtwire::find(satt.body,satt.size,vtwire::cc("dict"),keys) &&
                dictionaryEntry(keys.body,keys.size,10,"ResetDecoderBeforeDecoding",reset) &&
                reset.type == vtwire::cc("bulv") && reset.size > 8 && reset.body[8] == 9;
    r.decision = "sample-not-qualified";
    if (cfg->kind == session::Codec::Avc) {
      if (!avc::accessUnit(r.data,r.bytes,cfg->avc,&r.picture)) return false;
      r.isKey = r.picture.idr;
      r.showFrame = true;
    } else if (cfg->kind == session::Codec::Hevc) {
      if (!hevc::accessUnit(r.data,r.bytes,cfg->hevc,&r.hevcPicture)) return false;
      r.isHevc = true;
      r.isKey = r.hevcPicture.irap;
      r.showFrame = true;
    } else if (!cfg->accessUnit(r.data,r.bytes,&r.isKey,&r.showFrame)) return false;
  } else if (!sample(r.data,r.bytes)) return false;
  r.decision = "accept"; return true;
}
inline bool inputRequest(const uint8_t *m, uint32_t n, InputReport &r, const avc::Config *cfg) {
  if (!cfg) return inputRequest(m,n,r,static_cast<const codec::Config *>(nullptr));
  ScratchGuard guard{new codec::Config(),true};
  if (!guard.p) return false;
  guard.p->clear(); guard.p->avc=*cfg; guard.p->syncAvcInPlace();
  return inputRequest(m,n,r,guard.p);
}
struct FormatReport {
  uint32_t parameterType = 0, bytes = 0, declared = 0, codec = 0, width = 0, height = 0;
  uint32_t extensionBytes = 0, atomBytes = 0, avcBytes = 0;
  bool terminalZero = false;
  const char *decision = "missing-fds";
};
// QuickTime ImageDescription extensions alone may end in a zero u32. The
// native CM bridge includes it in the declared size. Recognize it only at an
// atom boundary and at the exact end; message/sample atoms remain strict.
inline bool imageExtensions(const uint8_t *p, uint32_t n, uint32_t &atomBytes, bool &terminalZero) {
  atomBytes = 0; terminalZero = false;
  if (!p) return false;
  const uint8_t *at = p, *end = p + n;
  vtwire::Atom a;
  unsigned count = 0;
  while (at != end) {
    if (end - at == 4 && !vtwire::be32(at)) { terminalZero = true; atomBytes = n - 4; return true; }
    if (++count > 128 || !vtwire::next(at, end, a)) return false;
  }
  atomBytes = n;
  return true;
}
inline bool format(const vtwire::ImageDescription &d, FormatReport *report = nullptr, codec::Config *config = nullptr) {
  using namespace vtwire;
  FormatReport local;
  FormatReport &r = report ? *report : local;
  r.codec = d.codec; r.width = d.width; r.height = d.height; r.extensionBytes = d.extensionsSize;
  r.avcBytes = 0;
  r.decision = "extension-layout";
  if (!imageExtensions(d.extensions, d.extensionsSize, r.atomBytes, r.terminalZero)) return false;
  r.decision = "codec";
  const bool isAvc = d.codec == cc("avc1");
  const bool isHevc = d.codec == cc("hvc1") || d.codec == cc("hev1");
  const bool isAv1 = d.codec == cc("av01");
  const bool isVp9 = d.codec == cc("vp09");
  if (!isAvc && !isHevc && !isAv1 && !isVp9) return false;
  r.decision = "dimensions";
  const uint32_t maxDim = (isAvc || isHevc) ? 7680u : 4096u;
  const uint64_t maxArea = (isAvc || isHevc) ? (138240ull * 256ull) : (4096ull * 2176ull);
  if (d.width < 64 || d.width > maxDim || d.height < 64 || d.height > maxDim ||
      uint64_t(d.width) * uint64_t(d.height) > maxArea || (d.width & 1) || (d.height & 1))
    return false;
  Atom protectedAtom;
  r.decision = "protected";
  if (find(d.extensions, r.atomBytes, cc("sinf"), protectedAtom)) return false;
  ScratchGuard guard{config?config:new codec::Config(),!config};
  codec::Config *parsed=guard.p;
  if (!parsed) { r.decision="no-memory"; return false; }
  parsed->clear();
  parsed->fourcc = d.codec;
  if (isAvc) {
    r.decision = "protected-or-hevc";
    if (find(d.extensions, r.atomBytes, cc("hvcC"), protectedAtom) || find(d.extensions, r.atomBytes, cc("av1C"), protectedAtom) ||
        find(d.extensions, r.atomBytes, cc("vpcC"), protectedAtom)) return false;
    r.decision = "avcC-missing-or-duplicate";
    Atom avcAtom;
    if (!unique(d.extensions, r.atomBytes, cc("avcC"), avcAtom)) return false;
    r.avcBytes = avcAtom.size;
    r.decision = "avcC-configuration";
    if (!avc::config(avcAtom.body, avcAtom.size, parsed->avc)) return false;
    parsed->syncAvcInPlace();
  } else if (isHevc) {
    r.decision = "protected-or-conflict";
    if (find(d.extensions, r.atomBytes, cc("avcC"), protectedAtom) || find(d.extensions, r.atomBytes, cc("av1C"), protectedAtom) ||
        find(d.extensions, r.atomBytes, cc("vpcC"), protectedAtom)) return false;
    r.decision = "hvcC-missing-or-duplicate";
    Atom hvcAtom;
    if (!unique(d.extensions, r.atomBytes, cc("hvcC"), hvcAtom)) return false;
    r.avcBytes = hvcAtom.size;
    r.decision = "hvcC-configuration";
    if (!hevc::config(hvcAtom.body, hvcAtom.size, parsed->hevc)) return false;
    parsed->syncHevcInPlace();
  } else if (isAv1) {
    r.decision = "protected-or-conflict";
    if (find(d.extensions, r.atomBytes, cc("avcC"), protectedAtom) || find(d.extensions, r.atomBytes, cc("hvcC"), protectedAtom) ||
        find(d.extensions, r.atomBytes, cc("vpcC"), protectedAtom)) return false;
    r.decision = "av1C-missing-or-duplicate";
    Atom av1Atom;
    if (!unique(d.extensions, r.atomBytes, cc("av1C"), av1Atom)) return false;
    r.avcBytes = av1Atom.size;
    r.decision = "av1C-configuration";
    if (!av1::config(av1Atom.body, av1Atom.size, d.width, d.height, parsed->av1)) return false;
    parsed->syncAv1InPlace();
  } else {
    r.decision = "protected-or-conflict";
    if (find(d.extensions, r.atomBytes, cc("avcC"), protectedAtom) || find(d.extensions, r.atomBytes, cc("hvcC"), protectedAtom) ||
        find(d.extensions, r.atomBytes, cc("av1C"), protectedAtom)) return false;
    r.decision = "vpcC-missing-or-duplicate";
    Atom vpcAtom;
    if (!unique(d.extensions, r.atomBytes, cc("vpcC"), vpcAtom)) return false;
    r.avcBytes = vpcAtom.size;
    r.decision = "vpcC-configuration";
    if (!vp9::config(vpcAtom.body, vpcAtom.size, d.width, d.height, parsed->vp9)) return false;
    parsed->syncVp9InPlace();
  }
  Atom colrAtom;
  if (find(d.extensions, r.atomBytes, cc("colr"), colrAtom)) {
    color::Cicp parsedColor;
    if (color::parseColrAtom(colrAtom.body, colrAtom.size, parsedColor)) parsed->color = parsedColor;
  }
  r.decision = "accept";
  return true;
}
inline bool format(const vtwire::ImageDescription &d, FormatReport *report, avc::Config *config) {
  ScratchGuard guard{config?new codec::Config():nullptr,config!=nullptr};
  if (config && !guard.p) return false;
  if (!format(d, report, guard.p)) return false;
  if (config) {
    if (guard.p->kind != session::Codec::Avc) return false;
    *config = guard.p->avc;
  }
  return true;
}
// Shared by dsta/dcan and by the real CoreMedia serializer host test.
inline bool formatRequest(const uint8_t *m, uint32_t n, FormatReport &r, codec::Config *config = nullptr) {
  using namespace vtwire;
  r = FormatReport{};
  r.decision = "message-layout";
  if (!message(m, n)) return false;
  Param p;
  r.decision = "missing-fds";
  if (!param(m, n, cc(",fds"), p)) return false;
  r.parameterType = p.type; r.bytes = p.size;
  if (p.size >= 4) r.declared = be32(p.value);
  r.decision = "fds-type";
  if (p.type != cc("=fds")) return false;
  ImageDescription d;
  r.decision = "image-description";
  if (!imageDescription(p.value, p.size, d)) return false;
  r.codec = d.codec; r.width = d.width; r.height = d.height; r.extensionBytes = d.extensionsSize;
  r.decision = "declared-size";
  if (r.declared != p.size) return false;
  return format(d, &r, config);
}
inline bool formatRequest(const uint8_t *m, uint32_t n, FormatReport &r, avc::Config *config) {
  ScratchGuard guard{config ? new codec::Config() : nullptr, config != nullptr};
  if (config && !guard.p) { r.decision = "no-memory"; return false; }
  if (!formatRequest(m, n, r, guard.p)) return false;
  if (config) {
    if (guard.p->kind != session::Codec::Avc) return false;
    *config = guard.p->avc;
  }
  return true;
}
inline bool extent(uint64_t offset, uint64_t stride, uint64_t rows, uint64_t width, uint64_t size) {
  return rows && width && stride >= width && offset <= size && width <= size-offset && rows-1 <= (size-offset-width)/stride;
}
inline bool layout(const native::Layout &l, uint64_t length, uint32_t expectW = 320, uint32_t expectH = 240) {
  const uint32_t bpp = (l.bitdepth == 10 && (l.format == vtwire::cc("x420") || l.format == vtwire::cc("xf20"))) ? 2u
                     : (l.bitdepth == 8  && (l.format == vtwire::cc("420v") || l.format == vtwire::cc("420f"))) ? 1u : 0u;
  return bpp && l.width == expectW && l.height == expectH && !(l.cropX & 1) && !(l.cropY & 1) &&
    l.stride >= (l.cropX + l.width) * bpp && l.scanlines >= l.cropY + l.height &&
    l.yOffset == 0 && l.uvOffset >= uint64_t(l.stride) * l.scanlines && l.bytes <= length &&
    extent(l.yOffset + uint64_t(l.cropY) * l.stride + uint64_t(l.cropX) * bpp, l.stride, l.height, uint64_t(l.width) * bpp, l.bytes) &&
    extent(l.uvOffset + uint64_t(l.cropY / 2) * l.stride + uint64_t(l.cropX) * bpp, l.stride, l.height / 2, uint64_t(l.width) * bpp, l.bytes);
}
struct Plane { uint64_t width = 0, height = 0, offset = 0, stride = 0; uint32_t nonlinear = 0; };
struct Surface {
  uint64_t base = 0, size = 0; uint32_t id = 0, format = 0, planes = 0; Plane plane[2];
};
inline bool surface(const Surface &s, uint32_t expectW = 320, uint32_t expectH = 240) {
  const uint32_t bpp = (s.format == vtwire::cc("x420") || s.format == vtwire::cc("xf20")) ? 2u
                     : ((s.format == vtwire::cc("420v") || s.format == vtwire::cc("420f")) ? 1u : 0u);
  return bpp && s.base && s.size && s.size <= kMaxSurfaceBytes && s.base <= UINT64_MAX-s.size && s.planes == 2 &&
    s.plane[0].width == expectW && s.plane[0].height == expectH &&
    s.plane[1].width == expectW / 2 && s.plane[1].height == expectH / 2 &&
    !s.plane[0].nonlinear && !s.plane[1].nonlinear &&
    extent(s.plane[0].offset, s.plane[0].stride, expectH, uint64_t(expectW) * bpp, s.size) &&
    extent(s.plane[1].offset, s.plane[1].stride, expectH / 2, uint64_t(expectW) * bpp, s.size) &&
    s.plane[1].offset >= s.plane[0].offset + uint64_t(expectH - 1) * s.plane[0].stride + uint64_t(expectW) * bpp;
}
inline bool placement(const Surface &s, uint32_t format, uint32_t width, uint32_t height, const Placement &at) {
  const bool ten = format == vtwire::cc("x420") || format == vtwire::cc("xf20");
  const bool fmtOk = ten || format == vtwire::cc("420v") || format == vtwire::cc("420f");
  if (!fmtOk || !s.size || s.size > kMaxCanvasBytes || s.format != format || s.planes != 2 ||
      !at.width || !at.height || ((at.x | at.y | at.dx | at.dy) & 1u) ||
      at.x > width || at.width > width - at.x || at.y > height || at.height > height - at.y)
    return false;
  const uint64_t bytes = ten ? 2u : 1u, chromaWidth = (at.width + 1u) / 2u, chromaHeight = (at.height + 1u) / 2u;
  const Plane &luma = s.plane[0], &chroma = s.plane[1];
  return !luma.nonlinear && !chroma.nonlinear && luma.width <= kMaxCanvasSide && luma.height <= kMaxCanvasSide &&
         luma.offset <= s.size && luma.stride <= s.size && chroma.offset <= s.size && chroma.stride <= s.size &&
         uint64_t(at.dx) + at.width <= luma.width && uint64_t(at.dy) + at.height <= luma.height &&
         at.dx / 2u + chromaWidth <= chroma.width && at.dy / 2u + chromaHeight <= chroma.height &&
         !((luma.offset | luma.stride | chroma.offset | chroma.stride) & (bytes - 1u)) &&
         extent(luma.offset + uint64_t(at.dy) * luma.stride + uint64_t(at.dx) * bytes, luma.stride, at.height, uint64_t(at.width) * bytes, s.size) &&
         extent(chroma.offset + uint64_t(at.dy / 2u) * chroma.stride + uint64_t(at.dx) * bytes, chroma.stride, chromaHeight, chromaWidth * 2u * bytes, s.size);
}
// Native 27.3 IOSurface lookup lock result. Plane+0x6c is a byte:
// IOSurfaceClientGetBytesPerRowOfPlane 0x1876b7978 uses ldrb, as does
// GetBaseAddressOfPlane 0x1876b7c2c. Neighbouring bytes are not this flag.
inline bool surfaceResult(const uint8_t *b, uint32_t n, uint32_t id, Surface &v, uint32_t expectW = 320, uint32_t expectH = 240) {
  if (!b || n != 0xc68) return false;
  auto u64 = [&](uint32_t at) { uint64_t x; memcpy(&x,b+at,8); return x; };
  auto u32 = [&](uint32_t at) { uint32_t x; memcpy(&x,b+at,4); return x; };
  v.base=u64(0); v.id=u32(0x18); v.size=u64(0x20); v.format=u32(0x48); v.planes=u32(0x58);
  for (unsigned p=0;p<2;++p) {
    const uint32_t at=0x88+p*0x98;
    v.plane[p]={u64(at),u64(at+8),u64(at+0x18),u64(at+0x20),b[at+0x6c]};
  }
  return v.id==id && surface(v, expectW, expectH);
}
// All calls under the session lock. Invalid input does not consume the one-AU
// budget. Cancellation suppresses success, settles an accepted frame once.
struct RejectedFrame { int64_t token = 0; int error = 0; };
// Independent of the single accepted AU. A full queue fails the transport, so
// the guest's send-error path completes its frame without losing a token.
struct RejectedFrames {
  static constexpr unsigned Capacity = 8;
  RejectedFrame frames[Capacity];
  unsigned head = 0, count = 0;
  bool push(int64_t token, int error) {
    if (!error || count == Capacity) return false;
    frames[(head + count) % Capacity] = {token,error}; ++count; return true;
  }
  bool pop(RejectedFrame &frame) {
    if (!count) return false;
    frame = frames[head]; head = (head + 1) % Capacity; --count; return true;
  }
};
// Undecodable random-access skipped pictures (e.g. post-seek HEVC RASL) retire with err=0, inf=3 and no IOSurface.
struct DroppedFrame { int64_t token = 0; uint64_t syncRequest = 0; bool sync = false; };
struct DroppedFrames {
  static constexpr unsigned Capacity = 8;
  DroppedFrame frames[Capacity] = {};
  unsigned head = 0, count = 0;
  bool push(int64_t token, uint64_t syncRequest = 0, bool sync = false) {
    if (count == Capacity) return false;
    frames[(head + count) % Capacity] = {token, syncRequest, sync};
    ++count;
    return true;
  }
  bool pop(DroppedFrame &frame) {
    if (!count) return false;
    frame = frames[head];
    head = (head + 1) % Capacity;
    --count;
    return true;
  }
  bool pop(int64_t &token) {
    DroppedFrame frame;
    if (!pop(frame)) return false;
    token = frame.token;
    return true;
  }
};
struct State {
  bool started = false, accepted = false, completed = false, terminal = false, cancelled = false;
  bool accept() { if (!started || accepted || terminal || cancelled) return false; accepted = true; return true; }
  bool complete() { if (!accepted || completed) return false; completed = true; return true; }
  bool success() const { return accepted && !completed && !cancelled; }
  // VT's WaitForAsynchronousFrames calls FinishDelayedFrames even after a
  // rejected sample. No native input means nothing to drain or terminate.
  void finish() { if (accepted) terminal = true; }
  void cancel() { cancelled = terminal = true; }
};
// Reassembles macOS 27.3 FlagFragment (0x10) guest dfrm/dtil messages whose
// serialized =sbf sample buffer exceeds the 2 MiB single-message limit.
// Ref: erhai vt/Sm8750VideoVTContract.h:591-738 (BSD-2-Clause-Patent).
struct FragmentAssembler {
  static constexpr uint32_t kMaxMetaBytes = 64u << 10;
  static constexpr uint32_t kMaxChunks = 16u;
  uint8_t *buf = nullptr;
  uint32_t cap = 0, sbfParaOff = 0, sbfLen = 0, chunks = 0;
  uint8_t uuid[16] = {};
  uint32_t type = 0;
  bool inProgress = false;

  bool active() const { return inProgress; }
  uint32_t totalBytes() const { return inProgress ? (sbfParaOff + 16u + sbfLen) : 0u; }

  template <class FreeFn>
  void reset(FreeFn &&freeFn) {
    if (buf) freeFn(buf, cap);
    buf = nullptr;
    cap = sbfParaOff = sbfLen = chunks = type = 0;
    memset(uuid, 0, sizeof uuid);
    inProgress = false;
  }

  template <class AllocFn, class FreeFn>
  bool reserve(uint32_t need, AllocFn &&allocFn, FreeFn &&freeFn) {
    if (need > kMaxMessageBytes) return false;
    if (need <= cap) return true;
    uint32_t next = cap ? cap : (need < (4u << 20) ? (need * 2u < 4096u ? 4096u : need * 2u) : (4u << 20));
    while (next < need) {
      if (next >= kMaxMessageBytes / 2u) { next = kMaxMessageBytes; break; }
      next <<= 1;
    }
    if (next > kMaxMessageBytes) next = kMaxMessageBytes;
    uint8_t *nb = static_cast<uint8_t *>(allocFn(next));
    if (!nb) return false;
    if (buf) {
      const uint32_t used = sbfParaOff + 16u + sbfLen;
      if (used) memcpy(nb, buf, used);
      freeFn(buf, cap);
    }
    buf = nb;
    cap = next;
    return true;
  }

  template <class AllocFn, class FreeFn>
  int push(const uint8_t *m, uint32_t n, bool isFinal, AllocFn &&allocFn, FreeFn &&freeFn) {
    vtwire::Header hdr;
    if (!m || n < vtwire::HeaderBytes || n > kMaxMessageBytes || !message(m, n) ||
        !vtwire::header(m, n, hdr) || (hdr.type != vtwire::cc("dfrm") && hdr.type != vtwire::cc("dtil")) ||
        (inProgress && hdr.type != type)) {
      reset(freeFn);
      return -12909;
    }
    if (!inProgress) {
      if (isFinal) return -12909;
      const uint8_t *at = m + vtwire::HeaderBytes, *end = m + n;
      vtwire::Atom a;
      uint32_t metaBytes = 0;
      const uint8_t *sbfPtr = nullptr;
      uint32_t sbfSlice = 0;
      while (vtwire::next(at, end, a)) {
        const uint32_t key = vtwire::be32(a.body);
        const uint32_t valType = vtwire::be32(a.body + 4);
        if (key == vtwire::cc(",sbf")) {
          if (valType != vtwire::cc("=sbf") || a.size <= 8u) { reset(freeFn); return -12909; }
          sbfPtr = a.body + 8;
          sbfSlice = a.size - 8u;
        } else {
          const uint32_t atomTotal = a.size + 8u;
          if (atomTotal > kMaxMetaBytes - metaBytes) { reset(freeFn); return -12909; }
          metaBytes += atomTotal;
        }
      }
      if (!metaBytes && !sbfSlice) { reset(freeFn); return -12909; }
      const uint32_t paraOff = vtwire::HeaderBytes + metaBytes;
      if (sbfSlice > kMaxMessageBytes - paraOff - 16u) { reset(freeFn); return -12909; }
      const uint32_t need = paraOff + 16u + sbfSlice;
      if (!reserve(need, allocFn, freeFn)) { reset(freeFn); return -12904; }
      memcpy(buf, m, vtwire::HeaderBytes);
      uint32_t dstOff = vtwire::HeaderBytes;
      at = m + vtwire::HeaderBytes;
      while (vtwire::next(at, end, a)) {
        if (vtwire::be32(a.body) == vtwire::cc(",sbf")) continue;
        const uint32_t atomTotal = a.size + 8u;
        memcpy(buf + dstOff, a.body - 8, atomTotal);
        dstOff += atomTotal;
      }
      sbfParaOff = paraOff;
      memset(buf + sbfParaOff, 0, 16u);
      if (sbfPtr && sbfSlice) memcpy(buf + sbfParaOff + 16u, sbfPtr, sbfSlice);
      sbfLen = sbfSlice;
      memcpy(uuid, hdr.uuid, 16u);
      type = hdr.type;
      chunks = 1;
      inProgress = true;
      return 0;
    }

    if (chunks >= kMaxChunks || memcmp(uuid, hdr.uuid, 16u) != 0) { reset(freeFn); return -12909; }
    const uint8_t *at = m + vtwire::HeaderBytes, *end = m + n;
    vtwire::Atom a;
    const uint8_t *sbfPtr = nullptr;
    uint32_t sbfSlice = 0;
    while (vtwire::next(at, end, a)) {
      if (vtwire::be32(a.body) != vtwire::cc(",sbf") ||
          vtwire::be32(a.body + 4) != vtwire::cc("=sbf") || a.size <= 8u) {
        reset(freeFn);
        return -12909;
      }
      sbfPtr = a.body + 8;
      sbfSlice = a.size - 8u;
    }
    if (!sbfPtr || !sbfSlice) {
      if (!isFinal || !sbfLen) { reset(freeFn); return -12909; }
    }
    const uint32_t prefix = sbfParaOff + 16u;
    if (sbfSlice) {
      if (sbfSlice > kMaxMessageBytes - prefix - sbfLen) { reset(freeFn); return -12909; }
      const uint32_t need = prefix + sbfLen + sbfSlice;
      if (!reserve(need, allocFn, freeFn)) { reset(freeFn); return -12904; }
      memcpy(buf + prefix + sbfLen, sbfPtr, sbfSlice);
      sbfLen += sbfSlice;
    }
    ++chunks;
    if (isFinal) {
      if (!sbfLen) { reset(freeFn); return -12909; }
      memcpy(buf, m, vtwire::HeaderBytes);
      vtwire::put32(buf + sbfParaOff + 0u, 16u + sbfLen);
      vtwire::put32(buf + sbfParaOff + 4u, vtwire::cc("para"));
      vtwire::put32(buf + sbfParaOff + 8u, vtwire::cc(",sbf"));
      vtwire::put32(buf + sbfParaOff + 12u, vtwire::cc("=sbf"));
      if (!message(buf, prefix + sbfLen)) { reset(freeFn); return -12909; }
    }
    return 0;
  }
};
} }
