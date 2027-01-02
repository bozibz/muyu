// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// SM8635 cliffs Iris 3.0 HFI Gen2 hardware video encoder (AVC & HEVC), Annex-B -> AVCC/HVCC,
// avcC/hvcC ConfigRecord, QuickTime ImageDescription (=fds), and CoreMedia CMSampleBuffer (=sbf).
// Portable, header-only, no kernel headers, no floating point.
#pragma once
#include <stdint.h>
#include <string.h>
#include "VideoOps.h"
#include "VideoIrq.h"
#include "VideoHfi.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"

namespace pianovideo {
namespace encode {

constexpr uint32_t CmdOpen = 0x01000003u, CmdClose = 0x01000004u, CmdStart = 0x01000005u, CmdStop = 0x01000006u,
                   CmdDrain = 0x01000007u, CmdResume = 0x01000008u, CmdBuffers = 0x01000009u;

// Iris HFI Gen2 encoder codec IDs, ports, buffer types, payload types, and property IDs.
constexpr uint32_t kCodecEncodeAvc = 2u;
constexpr uint32_t kCodecEncodeHevc = 4u;
constexpr uint32_t kPortNone = 0u, kPortBitstream = 1u, kPortRaw = 2u;
constexpr uint32_t kBufArp = 9u; // HFI_BUFFER_ARP (encoder persistent buffer, distinct from decoder Persist=12)
constexpr uint32_t kBufFlagHostHold = 0x200u;

constexpr uint32_t kPayloadNone = 0u, kPayloadU32 = 1u, kPayloadBuffer = 5u, kPayloadQ16 = 8u,
                   kPayloadU32Enum = 9u, kPayload32Packed = 10u, kPayload64Packed = 13u;

// HFI Gen2 system debug property IDs & masks (matches Iris VPU3x Q2 diagnostics).
constexpr uint32_t kPropDebugConfig = 0x0300000au;
constexpr uint32_t kPropDebugLogLevel = 0x0300000bu;
constexpr uint32_t kDebugConfigDefault = 0u;
constexpr uint32_t kDebugLogErrFatalHigh = 0x0000001cu; // FATAL(0x10) | ERROR(0x08) | HIGH(0x04); MEDIUM is 0x02, LOW 0x01; 待对照 muyu 实时 FDT/厂商模块核实 VPU30 Q2 位掩码定义

constexpr uint32_t kPropCodec = 0x03000100u;
constexpr uint32_t kPropColorFormat = 0x03000101u;
constexpr uint32_t kPropBitstreamRes = 0x03000103u;
constexpr uint32_t kPropLinearStrideScanline = 0x03000104u;
constexpr uint32_t kPropCropOffsets = 0x03000105u;
constexpr uint32_t kPropProfile = 0x03000107u;
constexpr uint32_t kPropLevel = 0x03000108u;
constexpr uint32_t kPropTier = 0x03000109u;
constexpr uint32_t kPropStage = 0x0300010au;
constexpr uint32_t kPropPipe = 0x0300010bu;
constexpr uint32_t kPropFrameRate = 0x0300010cu;
constexpr uint32_t kPropLumaChromaBitDepth = 0x0300010fu;
constexpr uint32_t kPropCabacSession = 0x03000121u;
constexpr uint32_t kPropBufHostMaxCount = 0x03000123u;
constexpr uint32_t kPropRateControl = 0x0300012au;
constexpr uint32_t kPropTimeDeltaRc = 0x0300012bu;
constexpr uint32_t kPropQpPacked = 0x0300012eu;
constexpr uint32_t kPropLtrCount = 0x03000134u;
constexpr uint32_t kPropLtrMark = 0x03000135u;
constexpr uint32_t kPropLtrUse = 0x03000136u;
constexpr uint32_t kPropLayerEncodingType = 0x03000138u;
constexpr uint32_t kPropLayerCount = 0x03000139u;
constexpr uint32_t kPropTotalBitrate = 0x0300013bu;
constexpr uint32_t kPropRequestSyncFrame = 0x03000145u;
constexpr uint32_t kPropMaxGopFrames = 0x03000146u;
constexpr uint32_t kPropMaxBFrames = 0x03000147u;
constexpr uint32_t kPropSeqHeaderMode = 0x03000149u;
constexpr uint32_t kPropSignalColorInfo = 0x03000155u;
constexpr uint32_t kPropPictureType = 0x03000162u;
constexpr uint32_t kPropRawResolution = 0x03000178u;
constexpr uint32_t kPropTotalPeakBitrate = 0x0300017cu;
constexpr uint32_t kPropComvBufCount = 0x03000193u;

constexpr uint32_t kColorFmtNv12 = 1u;
constexpr uint32_t kColorFmtP010 = 3u;
constexpr uint32_t kBitDepth8 = 0x00080008u;
constexpr uint32_t kBitDepth10 = 0x000a000au;
constexpr uint32_t kColorInfoBt709LimitedDefault = 0x14000003u;
constexpr uint32_t kRateControlVbrCfr = 0u;
constexpr uint32_t kRateControlCbrCfr = 1u;
constexpr uint32_t kRateControlOff = 3u; // erhai 28042d8d: software low-latency RC with explicit QP
constexpr uint32_t kHierPSlidingWindow = 1u;
constexpr uint32_t kDefaultQp = 20u;
constexpr uint32_t packedQp(uint32_t qp) { return (qp & 0xffu) | ((qp & 0xffu) << 8) | ((qp & 0xffu) << 16) | (7u << 24); }
constexpr uint32_t kSeqHeaderPrefixWithSyncFrame = 4u;
constexpr uint32_t kSyncFrameWithPrefixSeqHdr = 2u;
constexpr uint32_t kSessionErrorBegin = 0x04000000u, kSessionErrorEnd = 0x04ffffffu;

// Diagnostic bitmask flags (machdep.piano_video_enc_flags) for live SM8635 vpu30_2v.mbn bisecting.
constexpr uint32_t kEncFlagSkipCabac   = 1u << 0; // skip kPropCabacSession (0x03000121)
constexpr uint32_t kEncFlagSkipPeak    = 1u << 1; // skip kPropTotalPeakBitrate (0x0300017c)
constexpr uint32_t kEncFlagSkipComvCnt = 1u << 2; // skip kPropComvBufCount (0x03000193)
constexpr uint32_t kEncFlagSkipTier    = 1u << 3; // skip kPropTier (0x03000109)
constexpr uint32_t kEncFlagSkipColor   = 1u << 4; // skip kPropSignalColorInfo (0x03000155)
constexpr uint32_t kEncFlagSkipTdRc    = 1u << 5; // skip kPropTimeDeltaRc (0x0300012b)
constexpr uint32_t kEncFlagForceOppMax = 1u << 6; // force OPP 5 (533 MHz) for encoder core
constexpr uint32_t kEncFlagUseCbr      = 1u << 7; // send kRateControlCbrCfr (1) instead of VBR_CFR (0)

enum class Codec : uint32_t { Avc = kCodecEncodeAvc, Hevc = kCodecEncodeHevc };
constexpr uint32_t hfiCodecId(Codec c) { return c == Codec::Hevc ? kCodecEncodeHevc : kCodecEncodeAvc; }

struct Config {
  Codec codec = Codec::Avc;
  uint32_t width = 1280;
  uint32_t height = 720;
  uint32_t bitrate = 4000000;
  uint32_t fps = 30;
  uint32_t gop = 60;
  bool realTime = true;
  bool tenBit = false; // HEVC Main10 (x420 / P010) opt-in; strictly false for H.264 & 8-bit 420v/420f
  bool lowLatencyRc = false; // erhai 28042d8d: EnableLowLatencyRateControl (RC_OFF + explicit QP/LTR)
  uint32_t ltrCount = 0;     // long-term reference slots (0..2)
  uint32_t layers = 0;       // temporal layers (0 = none)
  uint32_t colorInfo = kColorInfoBt709LimitedDefault; // HFI_PROP_SIGNAL_COLOR_INFO (0x03000155)
  // Runtime diagnostic overrides (defaults preserve verified SM8635 auto behavior).
  uint32_t diagPipe = 0;                        // 0 = auto (4K HEVC->2, else 1), 1..kEncPipes explicit
  uint32_t diagStage = 0;                       // 0 = auto (2), 1..2 explicit
  int32_t diagProfile = -1;                     // -1 = auto (HEVC Main=0, AVC High=4), >=0 explicit
  int32_t diagLevel = -1;                       // -1 = auto (bitrate-aware), >=0 explicit
  uint32_t diagDbgMask = kDebugLogErrFatalHigh; // Q2 firmware debug log mask (default 0x1c; 待对照 muyu 实时 FDT/厂商模块核实)
  uint32_t diagFlags = 0;                       // kEncFlag* bitmask
};

constexpr uint32_t kEncSlots = 4u;
constexpr uint32_t kEncPipes = kVppPipes; // SM8635 cliffs Iris 3.0 2-pipe core (max explicit override / BIN sizing)
constexpr uint32_t kEncDefaultPipe = 1u;  // Verified on vpu30_2v.mbn: pipe=2 rejected on H.264 & non-4K HEVC (port 1 rc=-19)
constexpr uint32_t kEncPipe4kHevc = 2u;   // Verified on winZ24: 4K HEVC accepts pipe=2
constexpr uint32_t autoPipe(Codec c, uint32_t w, uint32_t h)
{
  return (c == Codec::Hevc && w >= 3840u && h >= 2160u) ? kEncPipe4kHevc : kEncDefaultPipe;
}
constexpr uint32_t resolvePipe(const Config &cfg)
{
  return (cfg.diagPipe >= 1u && cfg.diagPipe <= kEncPipes) ? cfg.diagPipe : autoPipe(cfg.codec, cfg.width, cfg.height);
}
constexpr uint32_t kEncArpBytes = 0x32000u; // msm_vidc_encoder_arp_size_iris33
constexpr uint32_t kEncIrqWaitMs = virq::kDefaultSliceMs; // 10 ms SPI 174 wait slice (eliminates 1 kHz poll)
constexpr uint32_t kEncPollFallbackMs = 2u;               // safe fallback when SPI 174 is unavailable/storm-tripped
constexpr uint32_t kEncDefaultAvccCap = 4u * 1024u * 1024u;
constexpr uint32_t kEncMaxAvccCap = 6u * 1024u * 1024u;

constexpr uint32_t encWaitMs(bool irqArmed) { return irqArmed ? kEncIrqWaitMs : kEncPollFallbackMs; }

// Reusable page-aligned buffer for encoder frame staging/messages (avoids per-frame IOMalloc(4 MiB) churn).
struct ReusableBuffer {
  uint8_t *data = nullptr;
  uint32_t cap = 0;
  uint32_t allocs = 0;
  uint32_t reuses = 0;
  uint32_t grows = 0;

  template <class AllocFn, class FreeFn>
  bool ensure(uint32_t need, uint32_t maxCap, AllocFn allocFn, FreeFn freeFn)
  {
    if (!need || need > maxCap) return false;
    if (data && need <= cap) {
      ++reuses;
      return true;
    }
    uint32_t nextCap = (need + 4095u) & ~4095u;
    if (nextCap > maxCap) nextCap = maxCap;
    uint8_t *next = allocFn(nextCap);
    if (!next) return false;
    if (data) {
      freeFn(data, cap);
      ++grows;
    }
    data = next;
    cap = nextCap;
    ++allocs;
    return true;
  }

  template <class FreeFn>
  void release(FreeFn freeFn)
  {
    if (data) {
      freeFn(data, cap);
      data = nullptr;
      cap = 0;
    }
  }
};

// Coherence-gated DC CIVAC dispatch for encoder DMA input/output buffers.
// Coherent platforms skip redundant CPU cache maintenance; non-coherent (and legacy mocks without dmaCoherent()) clean to PoC.
namespace detail {
template <class T, class = void> struct HasDmaCoherent { static constexpr bool value = false; };
template <class T>
struct HasDmaCoherent<T, decltype(void(static_cast<const T *>(nullptr)->dmaCoherent()))> {
  static constexpr bool value = true;
};
template <class T, class = void> struct HasCleanToPoc { static constexpr bool value = false; };
template <class T>
struct HasCleanToPoc<T, decltype(void(static_cast<T *>(nullptr)->cleanToPoc(static_cast<const void *>(nullptr), uint64_t(0))))> {
  static constexpr bool value = true;
};
template <class Hw, bool Has = HasDmaCoherent<Hw>::value> struct CoherenceQuery {
  static bool isCoherent(const Hw &) { return false; }
};
template <class Hw> struct CoherenceQuery<Hw, true> {
  static bool isCoherent(const Hw &hw) { return hw.dmaCoherent(); }
};
template <class Hw, bool Has = HasCleanToPoc<Hw>::value> struct CacheMaint {
  static void clean(Hw &, const void *, uint64_t) {}
};
template <class Hw> struct CacheMaint<Hw, true> {
  static void clean(Hw &hw, const void *ptr, uint64_t bytes)
  {
    if (ptr && bytes) hw.cleanToPoc(ptr, bytes);
  }
};
}  // namespace detail

template <class Hw>
inline bool isDmaCoherent(const Hw &hw) { return detail::CoherenceQuery<Hw>::isCoherent(hw); }

template <class Hw>
inline void cleanDmaRangeIfNonCoherent(Hw &hw, const void *ptr, uint64_t bytes)
{
  if (!isDmaCoherent(hw)) detail::CacheMaint<Hw>::clean(hw, ptr, bytes);
}

constexpr uint32_t encRawBytes(uint32_t w, uint32_t h, bool tenBit = false)
{
  return tenBit ? session::p010Bytes(w, h) : session::nv12Bytes(w, h);
}
constexpr uint32_t encBitstreamBytes(uint32_t w, uint32_t h)
{
  const uint32_t est = session::alignUp(w * h, 4096u);
  const uint32_t minSz = 2u * 1024u * 1024u;
  const uint32_t maxSz = 8u * 1024u * 1024u;
  return est < minSz ? minSz : (est > maxSz ? maxSz : est);
}
constexpr uint32_t encBinBytes(Codec c, uint32_t w, uint32_t h, bool tenBit = false)
{
  // Iris VPU 3.0 (2-pipe, 3-stage) encoder BIN scratch sizing (non-CQ; sized for max kEncPipes=2).
  // 10-bit P010 widens coded sample depth (10/8 = 1.25x) and aligns raw pitch to 256 B.
  const uint64_t lcu = (c == Codec::Hevc) ? 32ull : 16ull;
  const uint64_t wc = (uint64_t(w) + lcu - 1ull) / lcu * lcu;
  const uint64_t hc = (uint64_t(h) + lcu - 1ull) / lcu * lcu;
  const uint64_t aw = (uint64_t(w) + 31ull) & ~31ull;
  const uint64_t ah = (uint64_t(h) + 31ull) & ~31ull;
  const uint64_t mbs = (aw * ah) / 256ull;
  uint64_t bs0 = uint64_t(w) * uint64_t(h) * 3ull;
  if (mbs < 3680ull) bs0 <<= 1;
  else if (mbs <= 36864ull) bs0 >>= 2;
  else bs0 >>= 3;
  if (tenBit) bs0 = (bs0 * 5ull) / 4ull;
  bs0 = ((bs0 * 5ull) / 4ull + 4095ull) & ~4095ull;
  const uint64_t binBase = ((bs0 * 17ull) / 10ull + 255ull) & ~255ull;
  const uint64_t perPipe = ((binBase / 2ull + 255ull) & ~255ull) +
                           64ull * (((uint64_t(w) + 32ull) * (uint64_t(h) + 32ull)) >> 10) + 384ull;
  const uint64_t staged = (((((perPipe + 255ull) & ~255ull) * uint64_t(kEncPipes)) + 255ull) & ~255ull) * 3ull + 512ull;
  const uint64_t pitch = tenBit ? uint64_t(session::p010Stride(uint32_t(wc))) : wc;
  const uint64_t floorBytes = ((pitch * hc * 3ull) / 2ull + 4095ull) & ~4095ull;
  const uint64_t out = staged > floorBytes ? staged : floorBytes;
  return uint32_t((out + 4095ull) & ~4095ull);
}
constexpr uint32_t encComvBytes(uint32_t w, uint32_t h)
{
  return session::alignUp(((w + 15u) / 16u) * ((h + 15u) / 16u) * 256u + 4096u, 4096u);
}
constexpr uint32_t encNonComvBytes(uint32_t w, uint32_t h)
{
  const uint32_t est = encComvBytes(w, h);
  return est > (1024u * 1024u) ? est : (1024u * 1024u);
}
constexpr uint32_t encLineBytes(Codec c, uint32_t w, uint32_t h, bool tenBit = false)
{
  const uint32_t base = session::lineBytesFor(c == Codec::Avc ? session::Codec::Avc : session::Codec::Hevc, w, h);
  if (!tenBit) return base;
  // 10-bit P010 line buffer expands for 10-bit sample width and 256 B aligned row pitch.
  const uint32_t cw = session::alignUp(w, c == Codec::Hevc ? 32u : 16u);
  const uint32_t scaled = session::alignUp(uint32_t((uint64_t(base) * 5ull) / 4ull), 256u);
  const uint32_t pitchFloor = session::alignUp(session::p010Stride(cw) * 32u, 256u);
  return scaled > pitchFloor ? scaled : pitchFloor;
}
constexpr uint32_t encRefPicBytes(uint32_t w, uint32_t h, bool tenBit = false)
{
  if (tenBit) {
    // Encoder SCRATCH_2 uses two equal TP10 metadata stores. Decoder
    // output uses a shorter chroma metadata plane and a different height
    // alignment. Keep that sizing out of the reconstruction pool.
    const uint32_t pitch = session::irisTp10Width(w) / 3u * 4u; // multiple of 256
    const uint32_t luma = session::alignUp(pitch * session::alignUp(h, 32u), 4096u);
    const uint32_t chroma = session::alignUp(pitch * session::alignUp((h + 1u) / 2u, 32u), 4096u);
    const uint32_t columns = session::alignUp((w + 47u) / 48u, 64u);
    const uint32_t rows = session::alignUp((h + 3u) / 4u, 16u);
    return luma + chroma + 2u * session::alignUp(columns * rows, 4096u);
  }
  const uint32_t lumaChroma = (session::alignUp(h, 32u) + session::alignUp(h >> 1, 32u)) * session::alignUp(w, 128u);
  const uint32_t meta = session::alignUp(session::alignUp((w + 31u) / 32u, 64u) * session::alignUp((h + 7u) / 8u, 16u), 4096u);
  return lumaChroma + 2u * meta;
}
constexpr uint32_t encDpbBytes(uint32_t w, uint32_t h, bool tenBit = false, uint32_t ltrCount = 0)
{
  // One short-term reference, optional long-term references and three work pictures.
  return encRefPicBytes(w, h, tenBit) * (4u + ltrCount) + 4096u;
}

constexpr uint32_t autoLevel(uint32_t w, uint32_t h, uint32_t fps, uint32_t bitrate = 0)
{
  // HFI_H264_LEVEL_* enums (ITU-T H.264 Table A-1, High profile MaxBR = 1.25x Main):
  // L3.1=9 (17.5M), L4.0=11 (25M), L4.1=12 (62.5M), L4.2=13 (62.5M),
  // L5.0=14 (168.75M), L5.1=15 (300M), L5.2=16 (300M), L6.0=17 (300M).
  const uint64_t mbs = ((uint64_t(w) + 15ull) / 16ull) * ((uint64_t(h) + 15ull) / 16ull);
  const uint64_t mbps = mbs * (fps ? fps : 30u);
  const uint64_t br = bitrate;
  if (mbs <= 3600ull && mbps <= 108000ull && br <= 17500000ull) return 9u;     // Level 3.1 (720p30)
  if (mbs <= 8192ull && mbps <= 245760ull && br <= 25000000ull) return 11u;    // Level 4.0 (1080p30)
  if (mbs <= 8192ull && mbps <= 245760ull && br <= 62500000ull) return 12u;    // Level 4.1 (1080p30 high-br)
  if (mbs <= 8704ull && mbps <= 522240ull && br <= 62500000ull) return 13u;    // Level 4.2 (1080p60)
  if (mbs <= 22080ull && mbps <= 589824ull && br <= 168750000ull) return 14u;  // Level 5.0 (high-br <=1440p)
  if (mbs <= 36864ull && mbps <= 983040ull && br <= 300000000ull) return 15u;  // Level 5.1 (4K30)
  if (mbs <= 36864ull && mbps <= 2073600ull && br <= 300000000ull) return 16u; // Level 5.2 (4K60)
  return 17u;                                                                  // Level 6.0 (4K120)
}

constexpr uint32_t autoHevcLevel(uint32_t w, uint32_t h, uint32_t fps, uint32_t bitrate = 0)
{
  // HFI HEVC level indices (ITU-T H.265 Table A.8, Main tier MaxBR):
  // L3.1=4 (10M), L4.0=5 (12M), L4.1=6 (20M), L5.0=7 (25M), L5.1=8 (40M), L5.2=9 (60M).
  const uint64_t px = uint64_t(w) * uint64_t(h);
  const uint64_t pps = px * (fps ? fps : 30u);
  const uint64_t br = bitrate;
  if (px <= 983040ull && pps <= 33423360ull && br <= 10000000ull) return 4u;   // Level 3.1 (720p30)
  if (px <= 2228224ull && pps <= 66846720ull && br <= 12000000ull) return 5u;  // Level 4.0 (1080p30)
  if (px <= 2228224ull && pps <= 133693440ull && br <= 20000000ull) return 6u; // Level 4.1 (1080p60)
  if (px <= 8912896ull && pps <= 267386880ull && br <= 25000000ull) return 7u; // Level 5.0 (4K30)
  if (px <= 8912896ull && pps <= 534773760ull && br <= 40000000ull) return 8u; // Level 5.1 (4K60)
  return 9u;                                                                    // Level 5.2
}

inline bool initEncLayout(session::Layout &layout, const Config &cfg)
{
  using namespace session;
  if (cfg.width < 128u || cfg.height < 96u || cfg.width > 4096u || cfg.height > 4096u ||
      uint64_t(cfg.width) * uint64_t(cfg.height) > 4096ull * 2176ull || (cfg.width & 1u) || (cfg.height & 1u))
    return false;
  if ((cfg.tenBit && cfg.codec != Codec::Hevc) || cfg.ltrCount > 2u) return false;
  const uint32_t lcu = (cfg.codec == Codec::Hevc) ? 32u : 16u;
  layout.used = 0;
  layout.bytes = 0;
  layout.codec = (cfg.codec == Codec::Avc) ? session::Codec::Avc : session::Codec::Hevc;
  layout.tenBit = cfg.tenBit;
  layout.maxWidth = alignUp(cfg.width, lcu);
  layout.maxHeight = alignUp(cfg.height, lcu);
  layout.maxN = kEncSlots;
  layout.persistCap = kEncArpBytes;
  layout.dpbCap = encDpbBytes(layout.maxWidth, layout.maxHeight, cfg.tenBit, cfg.ltrCount);
  layout.rawCap = encRawBytes(layout.maxWidth, layout.maxHeight, cfg.tenBit);
  const uint32_t bsCap = encBitstreamBytes(layout.maxWidth, layout.maxHeight);

  // HFI Gen2 encoder port contract: ARP on port 0; internal scratch + DPB pool + BITSTREAM on port 1; RAW on port 2.
  if (!layout.add(kBufArp, 0, kEncArpBytes, kPortNone)) return false;
  if (!layout.add(Bin, 0, encBinBytes(cfg.codec, layout.maxWidth, layout.maxHeight, cfg.tenBit), kPortBitstream)) return false;
  if (!layout.add(Comv, 0, encComvBytes(layout.maxWidth, layout.maxHeight), kPortBitstream)) return false;
  if (!layout.add(NonComv, 0, encNonComvBytes(layout.maxWidth, layout.maxHeight), kPortBitstream)) return false;
  if (!layout.add(Line, 0, encLineBytes(cfg.codec, layout.maxWidth, layout.maxHeight, cfg.tenBit), kPortBitstream)) return false;
  if (!layout.add(Dpb, 0, layout.dpbCap, kPortBitstream)) return false;
  for (unsigned i = 0; i < kEncSlots; ++i)
    if (!layout.add(Raw, i, layout.rawCap, kPortRaw) || !layout.add(Bitstream, i, bsCap, kPortBitstream))
      return false;

  layout.arenaBytes = alignUp(layout.bytes, 2u * 1024u * 1024u);
  if (layout.arenaBytes > kMaxArenaBytes) return false;
  layout.arenaPages = layout.arenaBytes / kVideoIommuGranule;
  layout.tablePages = 4u + layout.arenaBytes / (2u * 1024u * 1024u);
  return true;
}

inline void putBe16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline void putBe32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
inline void putLe32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
inline void putLe64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
constexpr uint32_t cc(const char (&s)[5])
{
  return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) | (uint32_t(uint8_t(s[2])) << 8) | uint8_t(s[3]);
}

// Converts an Annex-B bitstream from Iris HFI encoder into 4-byte BE length-prefixed AVCC/HVCC NALs.
// If SPS/PPS (AVC) or VPS/SPS/PPS (HEVC) parameter sets are present in the frame, also writes the
// ISO 14496-15 avcC or hvcC configuration record into cfgOut (setting cfgLen > 0).
inline bool convertAnnexB(Codec codec, const uint8_t *src, uint32_t srcLen,
                          uint8_t *avccOut, uint32_t avccCap, uint32_t &avccLen,
                          uint8_t *cfgOut, uint32_t cfgCap, uint32_t &cfgLen, bool &isKey,
                          bool tenBit = false)
{
  avccLen = 0;
  cfgLen = 0;
  isKey = false;
  if (!src || !srcLen || !avccOut) return false;

  const uint8_t *vpsPtr = nullptr, *spsPtr = nullptr, *ppsPtr = nullptr;
  uint32_t vpsLen = 0, spsLen = 0, ppsLen = 0;

  auto findStart = [&](uint32_t from, uint32_t &scLen) -> uint32_t {
    for (uint32_t i = from; i + 2 < srcLen; ++i) {
      if (src[i] == 0 && src[i + 1] == 0) {
        if (src[i + 2] == 1) { scLen = 3; return i; }
        if (i + 3 < srcLen && src[i + 2] == 0 && src[i + 3] == 1) { scLen = 4; return i; }
      }
    }
    scLen = 0;
    return srcLen;
  };

  uint32_t scLen = 0;
  uint32_t pos = findStart(0, scLen);
  if (pos >= srcLen) return false;

  while (pos < srcLen) {
    const uint32_t nalStart = pos + scLen;
    uint32_t nextSc = 0;
    const uint32_t nextPos = findStart(nalStart, nextSc);
    uint32_t nalEnd = nextPos;
    while (nalEnd > nalStart && src[nalEnd - 1] == 0) --nalEnd;
    const uint32_t nalLen = nalEnd - nalStart;
    if (nalLen > 0) {
      const uint8_t *nal = src + nalStart;
      bool isParamSet = false;
      if (codec == Codec::Avc) {
        const uint8_t type = nal[0] & 0x1fu;
        if (type == 7u) { spsPtr = nal; spsLen = nalLen; isParamSet = true; }
        else if (type == 8u) { ppsPtr = nal; ppsLen = nalLen; isParamSet = true; }
        else if (type == 5u) { isKey = true; }
      } else {
        if (nalLen >= 2u) {
          const uint8_t type = (nal[0] >> 1) & 0x3fu;
          if (type == 32u) { vpsPtr = nal; vpsLen = nalLen; isParamSet = true; }
          else if (type == 33u) { spsPtr = nal; spsLen = nalLen; isParamSet = true; }
          else if (type == 34u) { ppsPtr = nal; ppsLen = nalLen; isParamSet = true; }
          else if (type == 19u || type == 20u || type == 21u) { isKey = true; }
        }
      }
      if (!isParamSet) {
        if (avccLen + 4u + nalLen > avccCap) return false;
        putBe32(avccOut + avccLen, nalLen);
        memcpy(avccOut + avccLen + 4u, nal, nalLen);
        avccLen += 4u + nalLen;
      }
    }
    pos = nextPos;
    scLen = nextSc;
  }

  if (cfgOut && cfgCap) {
    if (codec == Codec::Avc && spsPtr && spsLen >= 4u && ppsPtr && ppsLen >= 1u &&
        spsLen <= 0xffffu && ppsLen <= 0xffffu) {
      const uint32_t need = 8u + spsLen + 3u + ppsLen;
      if (need <= cfgCap) {
        uint32_t o = 0;
        cfgOut[o++] = 1u;
        cfgOut[o++] = spsPtr[1];
        cfgOut[o++] = spsPtr[2];
        cfgOut[o++] = spsPtr[3];
        cfgOut[o++] = 0xffu; // lengthSizeMinusOne = 3 (4 bytes)
        cfgOut[o++] = 0xe1u; // numOfSPS = 1
        putBe16(cfgOut + o, uint16_t(spsLen)); o += 2;
        memcpy(cfgOut + o, spsPtr, spsLen); o += spsLen;
        cfgOut[o++] = 1u;    // numOfPPS = 1
        putBe16(cfgOut + o, uint16_t(ppsLen)); o += 2;
        memcpy(cfgOut + o, ppsPtr, ppsLen); o += ppsLen;
        cfgLen = o;
      }
    } else if (codec == Codec::Hevc && vpsPtr && spsPtr && ppsPtr &&
               vpsLen <= 0xffffu && spsLen <= 0xffffu && ppsLen <= 0xffffu) {
      const uint32_t need = 23u + 5u + vpsLen + 5u + spsLen + 5u + ppsLen;
      if (need <= cfgCap) {
        memset(cfgOut, 0, 23u);
        cfgOut[0] = 1u;
        // Extract RBSP bytes [0..12] after the 2-byte HEVC NAL header so hvcC carries real PTL/level_idc.
        uint8_t ptl[13] = {};
        unsigned got = 0, z = 0;
        for (uint32_t j = 2u; j < spsLen && got < 13u; ++j) {
          const uint8_t b = spsPtr[j];
          if (z >= 2u && b == 3u) { z = 0; continue; }
          z = (b == 0u) ? (z + 1u) : 0u;
          ptl[got++] = b;
        }
        if (got == 13u) {
          memcpy(cfgOut + 1u, ptl + 1u, 12u);
        } else {
          cfgOut[1] = tenBit ? 0x02u : 0x01u; // general_profile_idc = Main10 (2) / Main (1)
          cfgOut[2] = 0x60u; // profile_compatibility_flags
          cfgOut[12] = 93u;  // general_level_idc fallback when synthetic SPS is short
        }
        cfgOut[13] = 0xf0u;
        cfgOut[15] = 0xfcu;
        cfgOut[16] = 0xfdu; // chroma_format_idc = 1 (4:2:0) for both 8-bit Main and 10-bit Main10
        cfgOut[17] = tenBit ? 0xfau : 0xf8u; // bitDepthLumaMinus8 (2 for 10-bit, 0 for 8-bit)
        cfgOut[18] = tenBit ? 0xfau : 0xf8u; // bitDepthChromaMinus8 (2 for 10-bit, 0 for 8-bit)
        cfgOut[21] = 0x03u; // lengthSizeMinusOne = 3 (4 bytes)
        cfgOut[22] = 3u;    // 3 NAL arrays: VPS, SPS, PPS
        uint32_t o = 23u;
        auto addArr = [&](uint8_t naluType, const uint8_t *p, uint32_t n) {
          cfgOut[o++] = uint8_t(0x80u | (naluType & 0x3fu));
          putBe16(cfgOut + o, 1u); o += 2;
          putBe16(cfgOut + o, uint16_t(n)); o += 2;
          memcpy(cfgOut + o, p, n); o += n;
        };
        addArr(32u, vpsPtr, vpsLen);
        addArr(33u, spsPtr, spsLen);
        addArr(34u, ppsPtr, ppsLen);
        cfgLen = o;
      }
    }
  }
  return avccLen > 0;
}

// Builds a QuickTime ImageDescription ("=fds") wrapping avcC/hvcC. Returns written bytes or 0.
inline uint32_t buildImageDescription(Codec codec, uint32_t w, uint32_t h, const uint8_t *cfg, uint32_t cfgLen,
                                      uint8_t *out, uint32_t cap)
{
  if (!out || !cfg || !cfgLen || w > 0xffffu || h > 0xffffu) return 0;
  const uint32_t extAtomLen = 8u + cfgLen;
  const uint32_t totalLen = 86u + extAtomLen;
  if (totalLen > cap) return 0;
  memset(out, 0, 86u);
  putBe32(out, totalLen);
  putBe32(out + 4u, codec == Codec::Avc ? cc("avc1") : cc("hvc1"));
  putBe16(out + 24u, 1u);          // data_ref_index
  putBe16(out + 32u, uint16_t(w)); // width
  putBe16(out + 34u, uint16_t(h)); // height
  putBe32(out + 36u, 72u << 16);   // horizresolution 72 dpi
  putBe32(out + 40u, 72u << 16);   // vertresolution 72 dpi
  putBe16(out + 48u, 1u);          // frame_count
  putBe16(out + 82u, 24u);         // depth
  putBe16(out + 84u, 0xffffu);     // color_table_id
  putBe32(out + 86u, extAtomLen);
  putBe32(out + 90u, codec == Codec::Avc ? cc("avcC") : cc("hvcC"));
  memcpy(out + 94u, cfg, cfgLen);
  return totalLen;
}

// Builds a CoreMedia serialized CMSampleBuffer ("=sbf") atom payload matching macOS 27's FigAtom format.
inline uint32_t buildSampleBuffer(int64_t ptsVal, int32_t ptsScale, int64_t durVal, int32_t durScale, bool isKey,
                                  const uint8_t *avcc, uint32_t avccLen, uint8_t *out, uint32_t cap)
{
  (void)isKey;
  if (!out || !avcc || !avccLen) return 0;
  // sbuf: nsmp(12) + ssiz(12) + stia(80) + sdat(8 + avccLen)
  const uint32_t inner = 12u + 12u + 80u + 8u + avccLen;
  const uint32_t total = 8u + inner;
  if (total > cap) return 0;
  uint32_t o = 0;
  putBe32(out + o, total); putBe32(out + o + 4u, cc("sbuf")); o += 8u;
  putBe32(out + o, 12u); putBe32(out + o + 4u, cc("nsmp")); putLe32(out + o + 8u, 1u); o += 12u;
  putBe32(out + o, 12u); putBe32(out + o + 4u, cc("ssiz")); putLe32(out + o + 8u, avccLen); o += 12u;
  putBe32(out + o, 80u); putBe32(out + o + 4u, cc("stia")); o += 8u;
  memset(out + o, 0, 72u);
  if (durScale > 0) {
    putLe64(out + o, uint64_t(durVal));
    putLe32(out + o + 8u, uint32_t(durScale));
    putLe32(out + o + 12u, 1u);
  }
  const int32_t effectiveScale = ptsScale > 0 ? ptsScale : 90000;
  putLe64(out + o + 24u, uint64_t(ptsVal));
  putLe32(out + o + 32u, uint32_t(effectiveScale));
  putLe32(out + o + 36u, 1u);
  o += 72u;
  putBe32(out + o, 8u + avccLen); putBe32(out + o + 4u, cc("sdat")); o += 8u;
  memcpy(out + o, avcc, avccLen);
  return total;
}

template <class Owner>
class Session {
 public:
  struct Output {
    uint64_t token = 0;
    uint32_t index = 0;
    uint32_t bytes = 0;
    uint32_t dataOffset = 0;
    uint32_t picture = 0;
    bool isKey = false;
  };
  Owner &o;
  session::Layout &layout;
  Config cfg;
  uint32_t sessionId = 0x56450001u;
  int error = 0;
  uint32_t firstErrorType = 0, firstErrorFlags = 0, firstErrorPort = 0, firstErrorPayload0 = 0;
  bool opened = false, inputStarted = false, outputStarted = false;
  bool startRawAck = false, startBsAck = false;
  bool draining = false, drainAck = false, lastSeen = false, paused = false, closed = false, cleanup = false;
  bool stopInDone = false, stopOutDone = false;
  bool coreFatal = false, recoverCleanup = false, watchdogSeen = false, faultSeen = false;
  int cleanupError = 0;
  uint32_t stopPending = 0, lastPicture = 0;
  bool rawOwned[kEncSlots] = {};
  bool bsQueued[kEncSlots] = {};
  Output outputs[kEncSlots] = {};
  unsigned outHead = 0, outCount = 0;
  uint64_t deadline = 0;
  uint32_t submitted = 0, encoded = 0;

  Session(Owner &owner, session::Layout &l) : o(owner), layout(l) {}

  // The firmware refused this session's stream and the core still answers: STOP and CLOSE suffice.
  // Ref: erhai 74349126 (BSD-2-Clause-Patent).
  bool sessionRecoverable() const
  {
    return !coreFatal && !watchdogSeen && !faultSeen;
  }
  int fail(int rc)
  {
    if (recoverCleanup && !cleanupError) cleanupError = rc;
    if (!error) error = rc;
    return error;
  }
  int fatalFail(int rc)
  {
    coreFatal = true;
    return fail(rc);
  }
  void dumpFwDiag()
  {
    if (!o.mem.uc) return;
    const uint32_t qh = hfi::qhdr(hfi::kDbgq);
    bool drained = false;
    auto drainQ2 = [&] {
      uint32_t bytes = 0;
      // Use o.tx so calling from failPkt() inside receive() never clobbers o.rx.
      for (unsigned n = 0; n < 256u; ++n) {
        if (hfi::read(o.mem, hfi::kDbgq, o.tx, sizeof o.tx, &bytes, [this] { o.hw.barrier(); })) break;
        char *line = reinterpret_cast<char *>(o.tx) + 16;
        if (!hfi::debugText(o.tx, bytes, line, sizeof o.tx - 16)) continue;
        while (*line) {
          const size_t chunk = strnlen(line, 400u);
          o.hw.note("VEnc fw-dbg level %08x [%.*s]", o.tx[1], int(chunk), line);
          line += chunk;
          drained = true;
        }
      }
    };
    drainQ2();
    // MSGQ may publish an error before Q2 publishes its diagnostic text.
    o.hw.sleepMs(2u);
    drainQ2();
    if (!drained) {
      o.hw.note("VEnc fw-dbg empty q2 r=%u w=%u", o.mem.ld(qh + hfi::kQRead), o.mem.ld(qh + hfi::kQWrite));
    }
    o.hw.barrier();
    char sfr[160] = {};
    hfi::sfrText(o.mem, sfr, sizeof sfr);
    if (sfr[0]) o.hw.note("VEnc SFR size %u [%s]", o.mem.ld(kSfrOffset), sfr);
  }
  int txDebugConfig()
  {
    if (o.ids.header == 0xffffffffu || o.ids.packet >= 0xfffffffeu) return fatalFail(kErrHfi);
    const uint32_t cfgVal = kDebugConfigDefault;
    const uint32_t lvlVal = cfg.diagDbgMask;
    hfi::begin(o.tx, 0u, o.ids);
    hfi::add(o.tx, kPropDebugConfig, 0u, kPayloadU32Enum, &cfgVal, 1u, o.ids, kPortNone);
    hfi::add(o.tx, kPropDebugLogLevel, 0u, kPayloadU32Enum, &lvlVal, 1u, o.ids, kPortNone);
    const int rc = o.send(o.tx[0], "VEnc-debug-cfg");
    return rc ? fatalFail(rc) : 0;
  }
  int failPkt(int rc, uint32_t type, uint32_t flags, uint32_t port, uint32_t payload0)
  {
    if (!error) {
      firstErrorType = type;
      firstErrorFlags = flags;
      firstErrorPort = port;
      firstErrorPayload0 = payload0;
      o.hw.note("VEnc RX err sid %08x rc %d type %08x flags %08x port %u payload0 %08x",
                sessionId, rc, type, flags, port, payload0);
      dumpFwDiag();
    }
    return fail(rc);
  }
  int tx(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const uint32_t *data = nullptr,
         unsigned words = 0, bool sysOpen = false)
  {
    if (words > hfi::kBufferWords - 16u) return fail(kErrHfi);
    hfi::begin(o.tx, sysOpen ? 0u : sessionId, o.ids);
    hfi::add(o.tx, type, flags, payload, data, words, o.ids, port);
    const int rc = o.send(o.tx[0], "VEnc-session");
    return rc ? fail(rc) : 0;
  }
  int prop(uint32_t id, uint32_t val, uint32_t port, uint32_t payload = kPayloadU32)
  {
    return tx(id, 0, port, payload, &val, 1u);
  }
  int pairProp(uint32_t id, uint32_t a, uint32_t b, uint32_t port)
  {
    const uint32_t v[2] = {a, b};
    return tx(id, 0, port, kPayload64Packed, v, 2u);
  }
  int queueBuf(session::Buffer &b, uint32_t dataSize, uint64_t token)
  {
    if (!b.capacity || b.queued || dataSize > b.capacity) return fail(kErrHfi);
    uint32_t v[16] = {b.type, b.index, b.iova(), 0, 0, b.capacity, 0, dataSize,
                      dataSize ? uint32_t(token) : 0u, dataSize ? uint32_t(token >> 32) : 0u, kBufFlagHostHold,
                      0, 0, 0, 0, 0};
    b.queued = true;
    const int rc = tx(CmdBuffers, kHfiHostIntr, b.port, kPayloadBuffer, v, 16u);
    if (rc) b.queued = false;
    return rc;
  }

  int openAndStart(uint32_t sid, const Config &c)
  {
    cfg = c;
    sessionId = sid;
    startRawAck = startBsAck = inputStarted = outputStarted = false;
    deadline = o.hw.nowUs() + 5000000ull;
    if (txDebugConfig()) return error;
    const uint32_t openSid = sessionId;
    if (tx(CmdOpen, kHfiHostIntr | kHfiHostResponse, kPortNone, kPayloadU32, &openSid, 1u, true)) return error;
    opened = true;
    const uint32_t target = o.mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQWrite);
    if (wait([this, target] { return o.mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQRead) == target; })) return error;

    const bool isHevc = (cfg.codec == Codec::Hevc);
    if (cfg.tenBit && !isHevc) return fail(-12910);
    const bool tenBit = cfg.tenBit;
    const uint32_t lcu = isHevc ? 32u : 16u;
    const uint32_t w = cfg.width, h = cfg.height;
    const uint32_t cw = session::alignUp(w, lcu), ch = session::alignUp(h, lcu);
    const uint32_t colorFmt = tenBit ? kColorFmtP010 : kColorFmtNv12;
    const uint32_t yStrBytes = tenBit ? session::p010Stride(cw) : session::nv12Stride(cw);
    const uint32_t yStr = tenBit ? (yStrBytes / 2u) : yStrBytes;
    const uint32_t yScan = tenBit ? session::p010Scanlines(ch) : session::nv12Scanlines(ch);
    const uint32_t uvScan = tenBit ? session::p010UvScanlines(ch) : session::nv12UvScanlines(ch);
    const uint32_t rawRes = (w << 16) | h;
    const uint32_t bsRes = (cw << 16) | ch;
    const uint32_t cropRight = (cw > w) ? (cw - w) : 0u;
    const uint32_t cropBottom = (ch > h) ? (ch - h) : 0u;
    const uint32_t bsCropRB = (cropRight << 16) | cropBottom;
    const uint32_t fps = (cfg.fps >= 1u && cfg.fps <= 120u) ? cfg.fps : 30u;
    const uint32_t bitrate = cfg.bitrate < 250000u ? 250000u : (cfg.bitrate > 160000000u ? 160000000u : cfg.bitrate);
    const uint32_t gop = cfg.gop > 0u ? (cfg.gop - 1u) : 59u;
    const uint32_t flags = cfg.diagFlags;
    const uint32_t pipeVal = resolvePipe(cfg);
    const uint32_t stageVal = (cfg.diagStage >= 1u && cfg.diagStage <= 2u) ? cfg.diagStage : 2u;
    const uint32_t profile = (cfg.diagProfile >= 0)
                                 ? uint32_t(cfg.diagProfile)
                                 : (isHevc ? (tenBit ? 2u : 0u) : 4u); // HEVC Main10=2 / Main=0 / AVC High=4
    const uint32_t level = (cfg.diagLevel >= 0)
                               ? uint32_t(cfg.diagLevel)
                               : (isHevc ? autoHevcLevel(w, h, fps, bitrate) : autoLevel(w, h, fps, bitrate));
    const uint32_t rcMode = cfg.lowLatencyRc ? kRateControlOff
                          : ((flags & kEncFlagUseCbr) ? kRateControlCbrCfr : kRateControlVbrCfr);

    // Session codec + input port (Port 2, RAW) properties. Encoders do NOT send CmdSubscribe.
    const uint32_t bitDepth = tenBit ? kBitDepth10 : kBitDepth8;
    const uint32_t colorInfo = cfg.colorInfo ? cfg.colorInfo : kColorInfoBt709LimitedDefault;
    if (prop(kPropCodec, hfiCodecId(cfg.codec), kPortNone, kPayloadU32Enum) ||
        prop(kPropColorFormat, colorFmt, kPortRaw, kPayloadU32Enum) ||
        prop(kPropLumaChromaBitDepth, bitDepth, kPortRaw, kPayloadU32) ||
        prop(kPropRawResolution, rawRes, kPortRaw, kPayload32Packed) ||
        pairProp(kPropCropOffsets, 0u, 0u, kPortRaw) ||
        pairProp(kPropLinearStrideScanline, (yStr << 16) | yScan, (yStr << 16) | uvScan, kPortRaw) ||
        (!(flags & kEncFlagSkipColor) && prop(kPropSignalColorInfo, colorInfo, kPortRaw, kPayload32Packed)) ||
        prop(kPropBufHostMaxCount, 64u, kPortRaw, kPayloadU32))
      return error;

    // Output port (Port 1, BITSTREAM) & session (Port 0) properties.
    if (prop(kPropBitstreamRes, bsRes, kPortBitstream, kPayload32Packed) ||
        pairProp(kPropCropOffsets, 0u, bsCropRB, kPortBitstream) ||
        prop(kPropFrameRate, fps << 16, kPortBitstream, kPayloadQ16) ||
        prop(kPropProfile, profile, kPortBitstream, kPayloadU32Enum) ||
        prop(kPropLevel, level, kPortBitstream, kPayloadU32Enum) ||
        (isHevc && !(flags & kEncFlagSkipTier) && prop(kPropTier, 0u, kPortBitstream, kPayloadU32Enum)) ||
        prop(kPropStage, stageVal, kPortNone, kPayloadU32) ||
        prop(kPropPipe, pipeVal, kPortNone, kPayloadU32) ||
        prop(kPropSeqHeaderMode, kSeqHeaderPrefixWithSyncFrame, kPortBitstream, kPayloadU32Enum) ||
        prop(kPropRateControl, rcMode, kPortBitstream, kPayloadU32Enum) ||
        (rcMode == kRateControlOff && prop(kPropQpPacked, packedQp(kDefaultQp), kPortBitstream, kPayload32Packed)) ||
        (cfg.ltrCount > 0u && prop(kPropLtrCount, cfg.ltrCount, kPortBitstream, kPayloadU32)) ||
        (cfg.layers > 0u &&
         (prop(kPropLayerEncodingType, kHierPSlidingWindow, kPortBitstream, kPayloadU32Enum) ||
          prop(kPropLayerCount, cfg.layers, kPortBitstream, kPayloadU32))) ||
        (!(flags & kEncFlagSkipTdRc) && prop(kPropTimeDeltaRc, 0u, kPortBitstream, kPayloadU32)) ||
        prop(kPropTotalBitrate, bitrate, kPortBitstream, kPayloadU32) ||
        (!(flags & kEncFlagSkipPeak) && prop(kPropTotalPeakBitrate, bitrate, kPortBitstream, kPayloadU32)) ||
        prop(kPropMaxGopFrames, gop, kPortBitstream, kPayloadU32) ||
        prop(kPropMaxBFrames, 0u, kPortBitstream, kPayloadU32) ||
        (!isHevc && !(flags & kEncFlagSkipCabac) && prop(kPropCabacSession, 1u, kPortBitstream, kPayloadU32)) ||
        prop(kPropBufHostMaxCount, 64u, kPortBitstream, kPayloadU32))
      return error;

    // Queue ARP (Port 0) + internal scratch buffers and DPB pool (Port 1).
    auto queueInternal = [&](uint32_t type) -> int {
      auto *b = layout.find(type, 0u);
      return b ? queueBuf(*b, 0u, 0u) : fail(kErrHfi);
    };
    if (queueInternal(kBufArp) ||
        queueInternal(session::Bin) ||
        (!(flags & kEncFlagSkipComvCnt) && prop(kPropComvBufCount, kEncSlots, kPortBitstream, kPayloadU32)) ||
        queueInternal(session::Comv) ||
        queueInternal(session::NonComv) ||
        queueInternal(session::Line) ||
        queueInternal(session::Dpb))
      return error;

    o.hw.note("VEnc start sid %08x codec %u %ubit raw %ux%u bs %ux%u crop %ux%u fps %u br %u prof %u lvl %u stg %u pipe %u rc %u dbg %#x flags %#x",
              sessionId, hfiCodecId(cfg.codec), tenBit ? 10u : 8u, w, h, cw, ch, cropRight, cropBottom, fps, bitrate,
              profile, level, stageVal, pipeVal, rcMode, cfg.diagDbgMask, flags);

    // Start both ports (RAW=2 then BITSTREAM=1), wait for BOTH ACKs, then pre-queue BITSTREAM output buffers.
    if (tx(CmdStart, kHfiHostIntr | kHfiHostResponse, kPortRaw, kPayloadNone) ||
        tx(CmdStart, kHfiHostIntr | kHfiHostResponse, kPortBitstream, kPayloadNone))
      return error;
    if (wait([this] { return startRawAck && startBsAck; }, 2000u)) return error;

    for (unsigned i = 0; i < kEncSlots; ++i) {
      auto *bs = layout.find(session::Bitstream, i);
      if (!bs || queueBuf(*bs, 0u, 0u)) return error ? error : fail(kErrHfi);
      bsQueued[i] = true;
    }
    return pump();
  }

  struct FrameOpts {
    uint32_t qp = 0;      // explicit QP when lowLatencyRc is enabled (0 = unchanged)
    int32_t markLtr = -1; // LTR slot index to mark (-1 = none)
    uint32_t useLtr = 0;  // LTR slot bitmask to predict from (0 = none)
  };

  int submit(const uint8_t *yPlane, uint32_t yStride, const uint8_t *uvPlane, uint32_t uvStride,
             uint32_t w, uint32_t h, uint64_t token, bool forceKey, const FrameOpts *opts = nullptr)
  {
    if (!inputStarted || cleanup || error || !yPlane || !uvPlane || w != cfg.width || h != cfg.height) return -22;
    if (paused) {
      const uint32_t cause = CmdDrain;
      if (tx(CmdResume, kHfiHostIntr | kHfiHostResponse, kPortRaw, kPayloadU32, &cause, 1u) ||
          tx(CmdResume, kHfiHostIntr | kHfiHostResponse, kPortBitstream, kPayloadU32, &cause, 1u))
        return error;
      paused = draining = drainAck = lastSeen = false;
      for (unsigned i = 0; i < kEncSlots; ++i) {
        auto *bs = layout.find(session::Bitstream, i);
        if (bs && !bs->queued && !bsQueued[i] && queueBuf(*bs, 0u, 0u) == 0) bsQueued[i] = true;
      }
    }
    int freeIdx = -1;
    for (unsigned i = 0; i < kEncSlots; ++i)
      if (!rawOwned[i]) { freeIdx = int(i); break; }
    if (freeIdx < 0) return 1; // back-pressure
    auto *rb = layout.find(session::Raw, unsigned(freeIdx));
    if (!rb || rb->queued || !o.dma.arena) return fail(kErrHfi);

    const bool tenBit = cfg.tenBit;
    const uint32_t bpp = tenBit ? 2u : 1u;
    const uint32_t rowBytes = w * bpp;
    if (yStride < rowBytes || uvStride < rowBytes) return -22;
    const uint32_t lcu = (cfg.codec == Codec::Hevc) ? 32u : 16u;
    const uint32_t cw = session::alignUp(w, lcu), ch = session::alignUp(h, lcu);
    const uint32_t dstStride = tenBit ? session::p010Stride(cw) : session::nv12Stride(cw);
    const uint32_t dstUvOff = tenBit ? session::p010UvOffset(cw, ch) : session::nv12UvOffset(cw, ch);
    const uint32_t filled = encRawBytes(cw, ch, tenBit);
    if (filled > rb->capacity || rb->off > layout.arenaBytes || filled > layout.arenaBytes - rb->off)
      return fail(kErrHfi);
    uint8_t *dstY = const_cast<uint8_t *>(o.dma.arena) + rb->off;
    uint8_t *dstUv = dstY + dstUvOff;
    for (uint32_t y = 0; y < h; ++y) memcpy(dstY + uint64_t(y) * dstStride, yPlane + uint64_t(y) * yStride, rowBytes);
    const uint32_t uvRows = (h + 1u) / 2u;
    for (uint32_t y = 0; y < uvRows; ++y) memcpy(dstUv + uint64_t(y) * dstStride, uvPlane + uint64_t(y) * uvStride, rowBytes);
    cleanDmaRangeIfNonCoherent(o.hw, dstY, filled);
    o.hw.barrier();

    if (forceKey && prop(kPropRequestSyncFrame, kSyncFrameWithPrefixSeqHdr, kPortRaw, kPayloadU32Enum)) return error;
    if (opts) {
      if (cfg.lowLatencyRc && opts->qp &&
          prop(kPropQpPacked, packedQp(opts->qp), kPortRaw, kPayload32Packed)) return error;
      if (cfg.ltrCount && opts->markLtr >= 0 &&
          prop(kPropLtrMark, uint32_t(opts->markLtr), kPortRaw, kPayloadU32)) return error;
      if (cfg.ltrCount && opts->useLtr &&
          prop(kPropLtrUse, opts->useLtr, kPortRaw, kPayloadU32)) return error;
    }
    rawOwned[freeIdx] = true;
    ++submitted;
    deadline = o.hw.nowUs() + 5000000ull;
    const int rc = queueBuf(*rb, filled, token);
    if (rc) rawOwned[freeIdx] = false;
    return rc;
  }

  bool popOutput(Output &out)
  {
    if (!outCount) return false;
    out = outputs[outHead];
    outHead = (outHead + 1u) % kEncSlots;
    --outCount;
    return true;
  }

  int releaseOutput(unsigned index)
  {
    if (index >= kEncSlots) return -22;
    auto *bs = layout.find(session::Bitstream, index);
    if (!bs || bs->queued || bsQueued[index]) return -22;
    if (!cleanup && !(drainAck && lastSeen)) {
      const int rc = queueBuf(*bs, 0u, 0u);
      if (rc) return rc;
      bsQueued[index] = true;
    }
    return 0;
  }

  int beginDrain()
  {
    if (error || cleanup) return -22;
    if (paused || draining) return 0;
    draining = true; drainAck = lastSeen = false;
    deadline = o.hw.nowUs() + 5000000ull;
    return tx(CmdDrain, kHfiHostIntr | kHfiHostResponse | kHfiHostNonDiscardable, kPortRaw, kPayloadNone);
  }
  bool inputsEmpty() const
  {
    for (bool owned : rawOwned) if (owned) return false;
    return true;
  }
  bool drainDone()
  {
    if (paused) return true;
    if (draining && drainAck && lastSeen && inputsEmpty() && !outCount) {
      draining = false; paused = true; return true;
    }
    return false;
  }

  int receive(const uint32_t *b, uint32_t bytes)
  {
    if (bytes < 64u || b[0] != bytes || b[1] != sessionId || closed) return 0;
    lastPicture = 0;
    const uint32_t before = uint32_t(error != 0);
    for (unsigned at = 32u; at < bytes; at += b[at / 4u]) {
      const uint32_t *p = b + at / 4u;
      if (p[0] < 32u || (p[0] & 3u) || p[0] > bytes - at) return fatalFail(kErrHfi);
      const uint32_t type = p[1], flags = p[2], port = p[4];
      const uint32_t payload0 = (p[0] >= 36u) ? p[8] : 0u;
      const bool isSysErr = (flags & kHfiFwSystemError) || (type > kHfiSysErrorBegin && type < kHfiSysErrorEnd);
      const bool isSessErr = (flags & kHfiFwSessionError) || (type > kSessionErrorBegin && type < kSessionErrorEnd);
      if (type == CmdStart && (port == kPortRaw || port == kPortBitstream)) {
        if (isSysErr) {
          coreFatal = true;
          failPkt(kErrHfi, type, flags, port, payload0);
        } else if (isSessErr || !(flags & kHfiFwSuccess)) {
          failPkt(kErrHfi, type, flags, port, payload0);
        } else if (port == kPortRaw) {
          startRawAck = true;
          inputStarted = true;
        } else {
          startBsAck = true;
          outputStarted = true;
        }
        continue;
      }
      if (type == CmdStop && stopPending == port) {
        if (isSysErr) {
          coreFatal = true;
          failPkt(kErrHfi, type, flags, port, payload0);
        } else if (flags & kHfiFwSuccess) {
          if (port == kPortRaw) stopInDone = true;
          else if (port == kPortBitstream) stopOutDone = true;
          stopPending = 0;
        } else if (cleanup && submitted == 0u) {
          o.hw.note("VEnc idle STOP port %u flags %08x payload0 %08x tolerated (submitted=0)", port, flags, payload0);
          if (port == kPortRaw) stopInDone = true;
          else if (port == kPortBitstream) stopOutDone = true;
          stopPending = 0;
        } else {
          coreFatal = true;
          failPkt(kErrHfi, type, flags, port, payload0);
        }
        continue;
      }
      if (isSysErr) {
        coreFatal = true;
        failPkt(kErrHfi, type, flags, port, payload0);
        continue;
      }
      if (isSessErr) {
        if (cleanup && submitted == 0u) {
          o.hw.note("VEnc idle teardown session-error type %08x flags %08x port %u payload0 %08x ignored",
                    type, flags, port, payload0);
        } else {
          failPkt(kErrHfi, type, flags, port, payload0);
        }
        continue;
      }
      if (type == kPropPictureType && port == kPortBitstream && p[0] >= 36u) lastPicture = p[8];
      if (type == 0x06000006u && draining) lastSeen = true;
      if (type == CmdDrain && draining && port == kPortRaw && (flags & kHfiFwSuccess)) drainAck = true;
      if (type == CmdClose && !(flags & kHfiFwSessionError) && (flags & kHfiFwSuccess)) closed = true;
      if (type == CmdBuffers && p[0] >= 96u) {
        const uint32_t *v = p + 8u;
        auto *buf = layout.find(v[0], v[1]);
        if (!buf) continue;
        if (v[2] != buf->iova() || v[6] > buf->capacity || v[7] > buf->capacity - v[6]) {
          o.hw.note("VEnc CmdBuffers reject type %u idx %u iova %08x/%08x off %u sz %u cap %u",
                    v[0], v[1], v[2], buf->iova(), v[6], v[7], buf->capacity);
          fatalFail(kErrHfi);
          continue;
        }
        buf->queued = false;
        if (v[0] == session::Raw && port == kPortRaw && v[1] < kEncSlots) {
          rawOwned[v[1]] = false;
        } else if (v[0] == session::Bitstream && port == kPortBitstream && v[1] < kEncSlots) {
          bsQueued[v[1]] = false;
          if (v[10] & 0x10000000u) lastSeen = true;
          if (v[7] > 0u && !cleanup) {
            if (!o.dma.arena || outCount == kEncSlots) { fail(kErrHfi); continue; }
            cleanDmaRangeIfNonCoherent(o.hw, const_cast<const uint8_t *>(o.dma.arena) + buf->off + v[6], v[7]);
            const uint64_t tok = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
            outputs[(outHead + outCount) % kEncSlots] = {tok, v[1], v[7], v[6], lastPicture, (lastPicture & 1u) != 0};
            ++outCount; ++encoded;
          } else if (!(v[10] & 0x10000000u) && !cleanup && !draining && outputStarted) {
            if (queueBuf(*buf, 0u, 0u) == 0) bsQueued[v[1]] = true;
          }
        }
      }
    }
    return error && !before ? error : 0;
  }

  int pump()
  {
    if (recoverCleanup && cleanupError) return cleanupError;
    int rc = 0;
    for (unsigned n = 0; n < 64u; ++n) {
      uint32_t bytes = 0;
      const int rd = hfi::read(o.mem, hfi::kMsgq, o.rx, sizeof o.rx, &bytes, [this] { o.hw.barrier(); });
      if (rd == 1) break;
      if (rd) return fatalFail(kErrHfi);
      const int got = receive(o.rx, bytes);
      if (got) rc = got;
    }
    o.drainDebug();
    if (o.ops.rd(kIris + kWrapperIntrStatus) & (1u << 3)) { watchdogSeen = true; rc = fatalFail(kErrWatchdog); }
    const vsmmu::Fault fault = vsmmu::fault(o.plan, o.ops);
    if (fault.fsr & vsmmu::kFsrFaults) { faultSeen = true; rc = fatalFail(kErrFault); }
    return (recoverCleanup && cleanupError) ? cleanupError : rc;
  }

  template <class Done>
  int wait(Done done, unsigned ms = 1000u)
  {
    virq::DeadlineWatchdog wdog;
    wdog.begin(o.hw.nowUs(), ms, virq::hwGen(o.hw));
    for (;;) {
      const uint64_t seen = virq::hwGen(o.hw);
      const int rc = pump();
      if (rc && (!cleanup || (recoverCleanup && cleanupError))) return rc;
      if (done()) return 0;
      const uint64_t now = o.hw.nowUs();
      if (wdog.expired(now)) return fatalFail(kErrHfiTimeout);
      if (virq::hwActive(o.hw)) virq::hwWait(o.hw, seen, wdog.sliceMs(now, true));
      else o.hw.sleepMs(1u);
    }
  }

  // Stop order: STOP(Port 2 RAW input) -> STOP(Port 1 BITSTREAM output) -> CLOSE(Port 0).
  // When recoverSession=true after a session-scoped error, STOP/CLOSE fence the arena without
  // treating the prior session error as fatal; any core-fatal error aborts immediately.
  int shutdown(bool recoverSession = false)
  {
    cleanup = true;
    recoverCleanup = recoverSession;
    if (recoverCleanup && !sessionRecoverable()) return error ? error : kErrHfi;
    int rc = 0;
    const uint32_t syncFlags = kHfiHostIntr | kHfiHostResponse | kHfiHostNonDiscardable;
    if (inputStarted) {
      stopPending = kPortRaw;
      if (!tx(CmdStop, syncFlags, kPortRaw, kPayloadNone)) { int w = wait([this] { return stopInDone; }); if (w && !rc) rc = w; }
      else if (recoverCleanup && !rc) rc = fatalFail(kErrHfi);
      if (recoverCleanup && cleanupError) return cleanupError;
    }
    if (outputStarted) {
      stopPending = kPortBitstream;
      if (!tx(CmdStop, syncFlags, kPortBitstream, kPayloadNone)) { int w = wait([this] { return stopOutDone; }); if (w && !rc) rc = w; }
      else if (recoverCleanup && !rc) rc = fatalFail(kErrHfi);
      if (recoverCleanup && cleanupError) return cleanupError;
    }
    if (opened) {
      if (!tx(CmdClose, syncFlags, kPortNone, kPayloadNone)) { int w = wait([this] { return closed; }); if (w && !rc) rc = w; }
      else if (recoverCleanup && !rc) rc = fatalFail(kErrHfi);
      if (recoverCleanup && cleanupError) return cleanupError;
    }
    // An error queued behind the CLOSE reply still keeps the arena with the core.
    const int tail = pump();
    if (tail && !rc) rc = tail;
    return rc;
  }
};

template <typename Job>
inline bool reclaimSubmittedJob(Job *jobs, unsigned count, uint64_t token, Job *outJob = nullptr)
{
  if (!jobs) return false;
  for (unsigned i = 0; i < count; ++i) {
    if (jobs[i].active && jobs[i].submitted && jobs[i].token == token) {
      if (outJob) *outJob = jobs[i];
      jobs[i] = Job{};
      return true;
    }
  }
  return false;
}

} // namespace encode
} // namespace pianovideo
