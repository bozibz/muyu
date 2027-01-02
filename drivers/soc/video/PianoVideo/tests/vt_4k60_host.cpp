// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host regression suite for PianoVideo VT 4K60 upgrade:
//   - AVC 4K High L5.1 admission + normalization
//   - HEVC Main / Main10 (10-bit P010) + multi-VPS/SPS/PPS retention + 4K alignment
//   - HEVC Random Access (IRAP/IDR/CRA/BLA/RASL/RADL), Seek DropNoOutput & bounded async cancel
//   - 4K60 5-stage latency histograms (VideoTiming.h) & FrameClock cadence (PianoVideoCadence.h)
//   - VideoDecodeControls policy & VP9 clean software-decode fallback
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "VideoTiming.h"
#include "VideoDecodeControls.h"
#include "VideoStreamState.h"
#include "VideoColor.h"
#include "VideoDirectAttributes.h"
#include "VideoDirect.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"
#include "vt/PianoVideoVTWire.h"
#include "vt/PianoVideoVTEnc.h"
#include "vt/PianoVideoVTContract.h"
#include "vt/PianoVideoHevcRandomAccess.h"
#include "vt/PianoVideoCadence.h"

namespace {

int gFailures = 0;
#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
      ++gFailures;                                                                          \
    }                                                                                       \
  } while (false)

struct BitW {
  std::vector<uint8_t> raw;
  unsigned bit = 0;
  void put(uint32_t v, unsigned n)
  {
    for (unsigned i = n; i; --i) {
      if (!bit) raw.push_back(0);
      raw.back() |= uint8_t(((v >> (i - 1u)) & 1u) << (7u - bit));
      bit = (bit + 1u) & 7u;
    }
  }
  void ue(uint32_t n)
  {
    ++n;
    unsigned bits = 0;
    for (uint32_t v = n; v; v >>= 1u) ++bits;
    put(0, bits - 1u);
    put(n, bits);
  }
  std::vector<uint8_t> finishAvc(uint8_t hdr)
  {
    put(1, 1);
    while (bit) put(0, 1);
    std::vector<uint8_t> out{hdr};
    unsigned zeros = 0;
    for (uint8_t b : raw) {
      if (zeros >= 2 && b <= 3) {
        out.push_back(3);
        zeros = 0;
      }
      out.push_back(b);
      zeros = b ? 0u : (zeros + 1u);
    }
    return out;
  }
  std::vector<uint8_t> finishHevcSps(uint8_t h0 = 0x42, uint8_t h1 = 0x01)
  {
    put(1, 1);
    while (bit) put(0, 1);
    std::vector<uint8_t> out{h0, h1};
    unsigned zeros = 0;
    for (uint8_t b : raw) {
      if (zeros >= 2 && b <= 3) {
        out.push_back(3);
        zeros = 0;
      }
      out.push_back(b);
      zeros = b ? 0u : (zeros + 1u);
    }
    return out;
  }
};

std::vector<uint8_t> makeHevcSps(uint32_t w, uint32_t h, uint8_t level, uint8_t profile, unsigned bitDepth)
{
  BitW b;
  b.put(0, 4); // vps_id
  b.put(0, 3); // max_sub_layers_minus1
  b.put(1, 1); // temporal_id_nesting
  b.put(0, 2); // profile_space
  b.put(0, 1); // tier
  b.put(profile, 5);
  b.put(profile == 2u ? 0x20000000u : 0x60000000u, 32);
  b.put(0, 32);
  b.put(0, 16);
  b.put(level, 8);
  b.ue(0); // sps_seq_parameter_set_id
  b.ue(1); // chroma_format_idc = 4:2:0
  b.ue(w);
  b.ue(h);
  b.put(0, 1); // conformance_window_flag
  b.ue(bitDepth - 8u);
  b.ue(bitDepth - 8u);
  b.ue(4); // log2_max_pic_order_cnt_lsb_minus4 (H.265 7.3.2.2.1)
  // Add sps_sub_layer_ordering_info so optional reorder/dpb parsing is exercised too.
  b.put(0, 1);
  b.ue(4); // max_dec_pic_buffering_minus1 -> 5
  b.ue(2); // max_num_reorder_pics -> 2
  b.ue(0);
  return b.finishHevcSps(0x42, 0x01);
}

std::vector<uint8_t> makeHevcSlice(uint8_t nalType, bool firstSlice = true, uint8_t payloadByte = 0xaf)
{
  const uint8_t h0 = uint8_t((nalType & 0x3fu) << 1);
  const uint8_t h1 = 0x01u;
  const uint8_t b2 = firstSlice ? 0x80u : 0x00u;
  return {h0, h1, b2, payloadByte};
}

std::vector<uint8_t> lengthPrefixAu(const std::vector<std::vector<uint8_t>> &nals)
{
  std::vector<uint8_t> out;
  for (const auto &n : nals) {
    const uint32_t sz = uint32_t(n.size());
    out.push_back(uint8_t(sz >> 24));
    out.push_back(uint8_t(sz >> 16));
    out.push_back(uint8_t(sz >> 8));
    out.push_back(uint8_t(sz));
    out.insert(out.end(), n.begin(), n.end());
  }
  return out;
}

void testAvc4K()
{
  using namespace pianovideo;
  BitW sb;
  sb.put(100, 8); sb.put(0x00, 8); sb.put(51, 8); sb.ue(0); // High Profile L5.1
  sb.ue(1); sb.ue(0); sb.ue(0); sb.put(0, 1); sb.put(0, 1); // 4:2:0 8-bit
  sb.ue(0); sb.ue(0); sb.ue(2); sb.ue(2); sb.put(0, 1); // log2_max_frame=0, pocType=0, log2_max_poc=2, refs=2, gaps=0
  sb.ue(239); sb.ue(134); // 240*16=3840 x 135*16=2160
  sb.put(1, 1); sb.put(1, 1); sb.put(0, 1); sb.put(0, 1);
  auto sps = sb.finishAvc(0x67);

  BitW pb;
  pb.ue(0); pb.ue(0); pb.put(1, 1); pb.put(0, 1); pb.ue(0); pb.ue(1); pb.ue(0);
  pb.put(1, 1); pb.put(2, 2); pb.ue(0); pb.ue(0); pb.ue(0); // weighted, bipred=2, se(0)x3 = ue(0)x3
  pb.put(0, 1); pb.put(0, 1); pb.put(0, 1); // deblocking, constrained_intra, redundant_pic
  pb.put(1, 1); pb.put(0, 1); pb.ue(0); // High profile: transform_8x8=1, scaling=0, second_chroma=se(0)=ue(0)
  auto pps = pb.finishAvc(0x68);

  std::vector<uint8_t> avcc{1, sps[1], sps[2], sps[3], 0xff, 0xe1, uint8_t(sps.size() >> 8), uint8_t(sps.size())};
  avcc.insert(avcc.end(), sps.begin(), sps.end());
  avcc.push_back(1);
  avcc.push_back(uint8_t(pps.size() >> 8));
  avcc.push_back(uint8_t(pps.size()));
  avcc.insert(avcc.end(), pps.begin(), pps.end());

  codec::Config cfg;
  cfg.clear();
  CHECK(avc::config(avcc.data(), uint32_t(avcc.size()), cfg.avc));
  cfg.syncAvcInPlace();
  CHECK(cfg.width == 3840u && cfg.height == 2160u && cfg.bitDepth == 8u);
  CHECK(cfg.hfiProfile() == 4u && cfg.hfiLevel() == 15u); // High + L5.1

  BitW idrB;
  idrB.ue(0); idrB.ue(7); idrB.ue(0); idrB.put(0, 4); idrB.ue(0); idrB.put(0, 6);
  auto idrNal = idrB.finishAvc(0x65);
  auto au = lengthPrefixAu({idrNal});
  bool isKey = false;
  CHECK(cfg.accessUnit(au.data(), uint32_t(au.size()), &isKey) && isKey);
  std::vector<uint8_t> out(au.size() + 256u);
  const uint32_t nLen = cfg.normalize(au.data(), uint32_t(au.size()), out.data(), uint32_t(out.size()), true);
  CHECK(nLen > au.size() && cfg.normalized(out.data(), nLen, &isKey) && isKey);
}

void testHevcMain10AndFullParams()
{
  using namespace pianovideo;
  const std::vector<uint8_t> vps{0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x99};
  const auto sps = makeHevcSps(3840u, 2160u, 153u, 2u, 10u);
  const std::vector<uint8_t> pps0{0x44, 0x01, 0xc1, 0x73, 0xd1, 0x89};
  const std::vector<uint8_t> pps1{0x44, 0x01, 0xc0, 0xf2, 0xa1, 0x11, 0x22};

  std::vector<uint8_t> hvcc(23, 0);
  hvcc[0] = 1;
  hvcc[1] = 2; // Main10
  hvcc[2] = 0x20;
  hvcc[12] = 153; // L5.1
  hvcc[16] = 0xfd; // chroma 4:2:0
  hvcc[17] = 0xfa; // bitDepthLumaMinus8 = 2 (10-bit)
  hvcc[18] = 0xfa; // bitDepthChromaMinus8 = 2 (10-bit)
  hvcc[21] = 0x03; // lengthSizeMinusOne = 3
  hvcc[22] = 3;    // 3 arrays (VPS, SPS, PPS x2)

  auto pushArray = [&](uint8_t type, const std::vector<std::vector<uint8_t>> &nals) {
    hvcc.push_back(uint8_t(0x80u | type));
    hvcc.push_back(uint8_t(nals.size() >> 8));
    hvcc.push_back(uint8_t(nals.size()));
    for (const auto &nal : nals) {
      hvcc.push_back(uint8_t(nal.size() >> 8));
      hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(), nal.begin(), nal.end());
    }
  };
  pushArray(32u, {vps});
  pushArray(33u, {sps});
  pushArray(34u, {pps0, pps1});

  codec::Config cfg;
  cfg.clear();
  CHECK(hevc::config(hvcc.data(), uint32_t(hvcc.size()), cfg.hevc));
  cfg.syncHevcInPlace();
  CHECK(cfg.bitDepth == 10u && cfg.width == 3840u && cfg.height == 2160u);
  CHECK(cfg.hfiProfile() == 2u && cfg.hfiLevel() == 8u);
  CHECK(cfg.hevc.s.maxDpb == 5u && cfg.hevc.s.maxReorder == 2u);
  // All 4 parameter NALs preserved cleanly (1 VPS + 1 SPS + 2 PPSs)!
  CHECK(cfg.hevc.paramCount == 4u && cfg.hevc.vpsCount == 1u && cfg.hevc.spsCount == 1u && cfg.hevc.ppsCount == 2u);

  // Config::same detects differences in PPS #2!
  auto hvccMut = hvcc;
  hvccMut.back() ^= 1u;
  codec::Config cfg2;
  cfg2.clear();
  CHECK(hevc::config(hvccMut.data(), uint32_t(hvccMut.size()), cfg2.hevc));
  cfg2.syncHevcInPlace();
  CHECK(!cfg.same(cfg2));

  // Normalization prepends ALL 4 parameter NALs cleanly when AU lacks inline params.
  auto craAu = lengthPrefixAu({makeHevcSlice(21u, true, 0x99)});
  std::vector<uint8_t> norm(512);
  const uint32_t nLen = cfg.normalize(craAu.data(), uint32_t(craAu.size()), norm.data(), uint32_t(norm.size()), true);
  CHECK(nLen == cfg.hevc.parameterBytes() + 4u + 4u);
  hevc::Picture np;
  CHECK(hevc::normalized(norm.data(), nLen, cfg.hevc, &np) && np.irap && np.cra && np.hasVps && np.hasSps && np.hasPps);

  // AU already carrying inline VPS+SPS+PPS does not duplicate parameter sets.
  auto inlineAu = lengthPrefixAu({vps, sps, pps0, makeHevcSlice(19u, true, 0x55)});
  const uint32_t nInline = cfg.normalize(inlineAu.data(), uint32_t(inlineAu.size()), norm.data(), uint32_t(norm.size()), true);
  CHECK(nInline == inlineAu.size());

  // 4K Main10 P010 Direct Output attributes + layout verification.
  const auto p10Attrs = direct::attributesFor(3840u, 2160u, 3840u, 2160u, 10u);
  CHECK(p10Attrs.pixelFormat == 0x78343230u && p10Attrs.bytesPerRowAlignment == 256u && p10Attrs.planeAlignment == 4096u);
  CHECK(p10Attrs.expectedStride == 7680u && p10Attrs.extendedPixelsBottom == 16u);
  CHECK(p10Attrs.expectedRawBytes == session::p010Bytes(3840u, 2160u));
}

void testHevcRandomAccessAndCancel()
{
  using namespace pianovideo;
  hevc::RandomAccessState ra;
  const auto craInline = [&] {
    hevc::Picture p{};
    p.irap = p.cra = p.firstSlice = true;
    p.hasVps = p.hasSps = p.hasPps = true;
    return p;
  }();
  const auto craBare = [&] {
    hevc::Picture p{};
    p.irap = p.cra = p.firstSlice = true;
    return p;
  }();
  const auto rasl = [&] { hevc::Picture p{}; p.rasl = p.firstSlice = true; return p; }();
  const auto radl = [&] { hevc::Picture p{}; p.radl = p.firstSlice = true; return p; }();
  const auto trail = [&] { hevc::Picture p{}; p.trail = p.firstSlice = true; return p; }();

  // First non-IRAP frame rejected cleanly.
  CHECK(ra.classify(trail, true) == hevc::RaAction::RejectWaitIrap);

  // Initial open-GOP CRA -> skip RASL (DropNoOutput), decode RADL & TRAIL.
  CHECK(ra.classify(craBare, true) == hevc::RaAction::PrependParamsAndDecode);
  CHECK(ra.classify(rasl, false) == hevc::RaAction::DropNoOutput);
  CHECK(ra.classify(rasl, false) == hevc::RaAction::DropNoOutput);
  CHECK(ra.classify(radl, false) == hevc::RaAction::Decode);
  CHECK(ra.classify(trail, false) == hevc::RaAction::Decode);

  // Continuous playback hitting mid-stream CRA keeps RASL decodable.
  CHECK(ra.classify(craInline, false) == hevc::RaAction::Decode);
  CHECK(ra.classify(rasl, false) == hevc::RaAction::Decode);

  // Seek resets random-access window so post-seek CRA prepends params and drops RASL!
  ra.reset(true);
  CHECK(ra.resets == 1u);
  CHECK(ra.classify(rasl, false) == hevc::RaAction::DropNoOutput); // stale pre-IRAP packet
  CHECK(ra.classify(craInline, false) == hevc::RaAction::PrependParamsAndDecode);
  CHECK(ra.classify(rasl, false) == hevc::RaAction::DropNoOutput);
  CHECK(ra.classify(trail, false) == hevc::RaAction::Decode);
  CHECK(ra.droppedRasl == 4u && ra.decodedRadl == 1u);

  // Direct single-rule hevc::Entry check (ref: erhai e91190e2):
  // initial CRA skips RASL; mid-stream CRA keeps RASL; BLA / seek CRA skips RASL; non-IRAP before open refused.
  {
    hevc::Entry e;
    CHECK(e.admit(1u) == hevc::Admission::Refuse);
    CHECK(e.admit(hevc::Cra) == hevc::Admission::Decode && e.begins);
    CHECK(e.admit(8u) == hevc::Admission::Skip && e.admit(9u) == hevc::Admission::Skip);
    CHECK(e.admit(6u) == hevc::Admission::Decode);
    CHECK(e.admit(hevc::Cra) == hevc::Admission::Decode && !e.begins);
    CHECK(e.admit(8u) == hevc::Admission::Decode);
    CHECK(e.admit(hevc::BlaWithLeading) == hevc::Admission::Decode && e.begins);
    CHECK(e.admit(9u) == hevc::Admission::Skip);
    CHECK(e.admit(19u) == hevc::Admission::Decode && e.begins);
    CHECK(e.admit(6u) == hevc::Admission::Decode);
    CHECK(e.admit(8u) == hevc::Admission::Skip);
  }

  // Verify DroppedFrames + Owner/Ledger/Guest cancel loop never leaks credits or poisons owner.
  stream::Owner owner;
  for (unsigned iter = 0; iter < 5u; ++iter) {
    uint32_t sid = 0;
    CHECK(owner.acquire(&sid) == 0 && owner.start(sid));
    stream::Ledger ledger;
    stream::Guest guest;
    vtcontract::DroppedFrames drops;
    CHECK(ledger.accept(100 + iter, 1u, true) && ledger.submit(100 + iter, 0u));
    CHECK(ledger.pictureZc(100 + iter, 1u));
    CHECK(drops.push(200 + iter));
    CHECK(guest.begin(iter + 1u, 0x44627566u, 1000u));

    // Simulate release of held ZC slot before close + bounded cancel.
    CHECK(ledger.releaseZc(1u, 100 + iter) && ledger.retire(100 + iter));
    guest.cancel();
    ledger.cancel();
    int64_t tok = 0;
    CHECK(drops.pop(tok) && tok == int64_t(200 + iter));
    CHECK(ledger.loansEmpty() && ledger.pending == 0u);
    CHECK(owner.closing(sid, false) == 0);
    owner.closed(false);
    CHECK(owner.phase == stream::Owner::Idle);
  }
}

void testTimingAndCadence()
{
  using namespace pianovideo;
  timing::PipelineTiming pt;
  cadence::FrameClock clk;
  clk.init(3840u, 2160u, 60u);
  CHECK(clk.highRate && clk.targetIntervalUs == 16667ull);
  CHECK(clk.targetPrefetchDepth(true, true) == 4u);
  CHECK(clk.workerWaitMs(true, 2u, false) == 2u);
  CHECK(clk.workerWaitMs(true, 0u, true) == 10u);

  cadence::FrameClock clk120;
  clk120.init(3840u, 2160u, 120u);
  CHECK(clk120.highRate && clk120.targetIntervalUs == cadence::kMinIntervalUs);
  CHECK(clk120.targetPrefetchDepth(true, true) == 6u);
  CHECK(clk120.targetPrefetchDepth(false, true) == 0u);
  cadence::FrameClock clk120Dur;
  clk120Dur.init(3840u, 2160u);
  clk120Dur.onSampleDuration(1, 120);
  CHECK(clk120Dur.targetIntervalUs == cadence::kMinIntervalUs);
  CHECK(clk120Dur.targetPrefetchDepth(true, true) == 6u);

  pt.reset(clk.targetIntervalUs);
  uint64_t t = 1000000ull;
  for (unsigned i = 1; i <= 200u; ++i) {
    const uint64_t tok = i * 1000ull;
    pt.onAccept(tok, t);
    pt.onSubmit(tok, t + 250u);
    pt.onEbd(tok, t + 1200u);
    const uint64_t fbdDelta = (i == 50u || i == 150u) ? 24000ull : 6000ull; // 2 intentional late spikes
    pt.onFbd(tok, t + 250u + fbdDelta);
    pt.onDirectOrCopyDone(tok, t + 250u + fbdDelta + 80u);
    pt.onEmit(tok, t + 250u + fbdDelta + 150u);
    pt.onAck(tok, t + 250u + fbdDelta + 650u);
    (void)clk.onDelivered(t + fbdDelta, fbdDelta);
    t += 16667ull;
  }

  const auto &hFbd = pt.stages[unsigned(timing::Stage::SubmitFbd)];
  CHECK(hFbd.count == 200u && hFbd.lateCount == 2u);
  CHECK(hFbd.minUs == 6000u && hFbd.maxUs == 24000u);
  CHECK(hFbd.avgUs() >= 6000u && hFbd.avgUs() < 7000u);
  CHECK(hFbd.p95BucketUpperUs() == 8000u);
  CHECK(pt.stages[unsigned(timing::Stage::FbdDirect)].avgUs() == 80u);
  CHECK(clk.delivered == 200u);

  // 4K 30fps without explicit fps/duration adapts without counting every frame as late.
  cadence::FrameClock clk4k30;
  clk4k30.init(3840u, 2160u);
  uint64_t t30 = 1000000ull;
  for (unsigned i = 0; i < 10u; ++i) {
    (void)clk4k30.onDelivered(t30, 8000u);
    t30 += 33333ull;
  }
  CHECK(clk4k30.lateFrames == 0u && clk4k30.targetIntervalUs >= 30000ull && clk4k30.targetIntervalUs <= 36000ull);
  CHECK(clk4k30.onDelivered(t30 + 50000ull, 8000u) && clk4k30.lateFrames == 1u);

  // Histogram overflow p95 reports clamped maxUs instead of UINT32_MAX.
  timing::Histogram hOv;
  for (unsigned i = 0; i < 10u; ++i) hOv.record(42000u, 16667ull);
  CHECK(hOv.p95BucketUpperUs() == 42000u);
}

void testDecodeControlsAndVp9Fallback()
{
  using namespace pianovideo;
  controls::DecodeControls ctl;
  CHECK(ctl.vp9Mode == controls::Vp9Mode::DisabledFallbackSw);

  // Reject before VPU or memory acquisition, including portrait and
  // cropped streams whose shown area alone would fit the panel.
  const auto native=controls::muyuNativeControls();
  CHECK(geometry::nativeFrameFits(4096,2176) && geometry::nativeFrameFits(2176,4096));
  CHECK(!geometry::nativeFrameFits(4096,2177) && !geometry::nativeFrameFits(4097,2048));
  CHECK(!geometry::nativeFrameFits(0,2160) && !geometry::nativeFrameFits(~0u,~0u));
  for (auto codec : {session::Codec::Avc,session::Codec::Hevc}) {
    for (unsigned depth : {8u,10u}) {
      if (codec==session::Codec::Avc && depth!=8u) continue;
      for (bool direct : {true,false}) {
        const auto huge=controls::evaluate(native,{codec,7680u,4320u,depth,8u,false,direct});
        CHECK(huge.verdict==controls::Verdict::UnsupportedResolution && huge.vtStatus==-12910);
        CHECK(!huge.geom.valid && !huge.geom.peakWiredBytes);
      }
      CHECK(controls::evaluate(native,{codec,3840u,2160u,depth,8u,false,true}).vtStatus==0);
      CHECK(controls::evaluate(native,{codec,2160u,3840u,depth,8u,false,true}).vtStatus==0);
    }
  }
  // Default VP9 cleanly returns kUnsupported (-12910) -> SW decode fallback.
  auto rVp9Off = controls::evaluate(ctl, {session::Codec::Vp9, 1920u, 1080u, 8u, 8u, false, true});
  CHECK(rVp9Off.verdict == controls::Verdict::Vp9FallbackSw && rVp9Off.vtStatus == -12910);

  // Opt-in VP9 admits within 12 GB limits.
  ctl.vp9Mode = controls::Vp9Mode::EnabledBringup;
  auto rVp9On = controls::evaluate(ctl, {session::Codec::Vp9, 3840u, 2160u, 10u, 8u, false, true});
  CHECK(rVp9On.verdict == controls::Verdict::Admit && rVp9On.vtStatus == 0);
  CHECK(rVp9On.geom.peakWiredBytes <= geometry::kMuyuDirectSessionCapBytes);
  // Reproduce the on-device first format change. Never reduce the VP9
  // reservation to the pre-PSC hint in order to fit a tight session.
  geometry::Spec vp9;
  vp9.codec=session::Codec::Vp9;
  vp9.width=3840u;
  vp9.height=2160u;
  vp9.requestedN=9u;
  const auto vp9Plan=geometry::compute(vp9);
  CHECK(vp9Plan.valid && vp9Plan.dpbCount==11u && vp9Plan.peakWiredBytes<=geometry::kMuyuDirectSessionCapBytes);
  vp9.budgetBytes=vp9Plan.peakWiredBytes-1u;
  CHECK(!geometry::compute(vp9).valid);
  vp9.budgetBytes=vp9Plan.peakWiredBytes;
  CHECK(geometry::compute(vp9).dpbCount==11u);
  vp9.budgetBytes=0;
  vp9.width=1920u;vp9.height=1080u;
  CHECK(geometry::compute(vp9).dpbCount==9u);
  vp9.width=3840u;vp9.height=2160u;vp9.codec=session::Codec::Avc;
  CHECK(geometry::compute(vp9).dpbCount==9u);

  // 4K60 HEVC Main10 admitted within 448 MiB Direct Output budget + Portrait/DCI 4K supported.
  auto rHevc4k10 = controls::evaluate(ctl, {session::Codec::Hevc, 3840u, 2160u, 10u, 12u, false, true});
  CHECK(rHevc4k10.verdict == controls::Verdict::Admit && rHevc4k10.geom.peakWiredBytes <= geometry::kMuyuDirectSessionCapBytes);
  CHECK(controls::evaluate(ctl, {session::Codec::Hevc, 2160u, 3840u, 10u, 8u, false, true}).verdict == controls::Verdict::Admit);
  CHECK(controls::evaluate(ctl, {session::Codec::Avc, 4096u, 2160u, 8u, 8u, false, true}).verdict == controls::Verdict::Admit);

  // Relaxed container/codec edge cases: hvcC level=0 mismatch, 2-byte lengthSize, Dolby Vision NAL 62.
  {
    const auto sps = makeHevcSps(3840u, 2160u, 153u, 2u, 10u);
    const std::vector<uint8_t> pps{0x44, 0x01, 0xc1, 0x73, 0xd1, 0x89};
    std::vector<uint8_t> hvcc(23, 0);
    hvcc[0] = 1; hvcc[1] = 0x02u; hvcc[12] = 0u; // level=0 in box header mismatches SPS level 153
    hvcc[16] = 0xfdu; hvcc[17] = 0xfau; hvcc[18] = 0xfau; hvcc[21] = 0x01u; // lengthSizeMinusOne=1 -> 2-byte NAL len
    hvcc[22] = 2u;
    auto pushArr = [&](uint8_t nt, const std::vector<uint8_t> &nal) {
      hvcc.push_back(uint8_t(0x80u | nt));
      hvcc.push_back(0); hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size() >> 8)); hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(), nal.begin(), nal.end());
    };
    pushArr(33u, sps); pushArr(34u, pps);
    codec::Config hc;
    CHECK(hevc::config(hvcc.data(), uint32_t(hvcc.size()), hc.hevc) && hc.hevc.lengthSize == 2u);
    hc.syncHevcInPlace();
    const auto idr = makeHevcSlice(19u, true);
    const std::vector<uint8_t> dvRpu{0x7cu, 0x01u, 0x19u, 0x08u}; // NAL type 62 (Dolby Vision RPU)
    std::vector<uint8_t> au2;
    auto push2 = [&](const std::vector<uint8_t> &n) {
      au2.push_back(uint8_t(n.size() >> 8)); au2.push_back(uint8_t(n.size()));
      au2.insert(au2.end(), n.begin(), n.end());
    };
    push2(idr); push2(dvRpu);
    bool isKey = false;
    CHECK(hc.accessUnit(au2.data(), uint32_t(au2.size()), &isKey) && isKey);
    std::vector<uint8_t> out(256);
    const uint32_t nLen = hc.normalize(au2.data(), uint32_t(au2.size()), out.data(), uint32_t(out.size()), true);
    CHECK(nLen > 0 && hc.normalized(out.data(), nLen, &isKey) && isKey);
  }

  // Disabling HEVC 10-bit falls back cleanly to SW decode.
  ctl.allowHevc10Bit = false;
  auto rNo10 = controls::evaluate(ctl, {session::Codec::Hevc, 1920u, 1080u, 10u, 8u, false, true});
  CHECK(rNo10.verdict == controls::Verdict::UnsupportedBitDepth && rNo10.vtStatus == -12910);

  // Protected content, >7680 / >4K-only codecs, and impossible RAM cap all cleanly return -12910.
  CHECK(controls::evaluate(ctl, {session::Codec::Avc, 1920u, 1080u, 8u, 8u, true, true}).verdict == controls::Verdict::ProtectedContent);
  auto rHevc8k = controls::evaluate(ctl, {session::Codec::Hevc, 7680u, 4320u, 8u, 8u, false, true});
  CHECK(rHevc8k.verdict == controls::Verdict::Admit && rHevc8k.geom.peakWiredBytes <= geometry::kMuyu8KDirectSessionCapBytes);
  CHECK(controls::evaluate(ctl, {session::Codec::Av1, 7680u, 4320u, 8u, 8u, false, true}).verdict == controls::Verdict::UnsupportedResolution);
  CHECK(controls::evaluate(ctl, {session::Codec::Vp9, 7680u, 4320u, 8u, 8u, false, true}).verdict == controls::Verdict::UnsupportedResolution);
  CHECK(controls::evaluate(ctl, {session::Codec::Hevc, 8192u, 4320u, 8u, 8u, false, true}).verdict == controls::Verdict::UnsupportedResolution);
  ctl.maxWiredBytes = 16u << 20;
  CHECK(controls::evaluate(ctl, {session::Codec::Avc, 3840u, 2160u, 8u, 8u, false, false}).verdict == controls::Verdict::Exceeds12GbBudget);
  ctl.maxWiredBytes8K = 128u << 20;
  CHECK(controls::evaluate(ctl, {session::Codec::Hevc, 7680u, 4320u, 8u, 8u, false, true}).verdict == controls::Verdict::Exceeds12GbBudget);
}

void test8KDecodeContracts()
{
  using namespace pianovideo;
  // AVC 8K High Profile Level 6.0 (7680x4320 = 480x270 MBs) config + VT format check.
  BitW sb;
  sb.put(100, 8); sb.put(0x00, 8); sb.put(60, 8); sb.ue(0); // High L6.0
  sb.ue(1); sb.ue(0); sb.ue(0); sb.put(0, 1); sb.put(0, 1);
  sb.ue(0); sb.ue(0); sb.ue(2); sb.ue(4); sb.put(0, 1);
  sb.ue(479); sb.ue(269); // 480*16=7680 x 270*16=4320
  sb.put(1, 1); sb.put(1, 1); sb.put(0, 1); sb.put(0, 1);
  auto spsAvc = sb.finishAvc(0x67);
  BitW pb;
  pb.ue(0); pb.ue(0); pb.put(1, 1); pb.put(0, 1); pb.ue(0); pb.ue(1); pb.ue(0);
  pb.put(1, 1); pb.put(2, 2); pb.ue(0); pb.ue(0); pb.ue(0);
  pb.put(0, 1); pb.put(0, 1); pb.put(0, 1); pb.put(1, 1); pb.put(0, 1); pb.ue(0);
  auto ppsAvc = pb.finishAvc(0x68);
  std::vector<uint8_t> avcc{1, spsAvc[1], spsAvc[2], spsAvc[3], 0xff, 0xe1, uint8_t(spsAvc.size() >> 8), uint8_t(spsAvc.size())};
  avcc.insert(avcc.end(), spsAvc.begin(), spsAvc.end());
  avcc.push_back(1);
  avcc.push_back(uint8_t(ppsAvc.size() >> 8));
  avcc.push_back(uint8_t(ppsAvc.size()));
  avcc.insert(avcc.end(), ppsAvc.begin(), ppsAvc.end());

  codec::Config cfgAvc;
  cfgAvc.clear();
  CHECK(avc::config(avcc.data(), uint32_t(avcc.size()), cfgAvc.avc));
  cfgAvc.syncAvcInPlace();
  CHECK(cfgAvc.width == 7680u && cfgAvc.height == 4320u && cfgAvc.hfiLevel() == 17u);

  // HEVC 8K Main10 Level 6.0 (7680x4320) config + P010 Direct attributes + 128 MiB surface contract.
  const auto spsHevc = makeHevcSps(7680u, 4320u, 180u, 2u, 10u);
  const std::vector<uint8_t> ppsHevc{0x44, 0x01, 0xc1, 0x73, 0xd1, 0x89};
  std::vector<uint8_t> hvcc(23, 0);
  hvcc[0] = 1; hvcc[1] = 2; hvcc[2] = 0x20; hvcc[12] = 180;
  hvcc[16] = 0xfd; hvcc[17] = 0xfa; hvcc[18] = 0xfa; hvcc[21] = 0x03; hvcc[22] = 2;
  auto pushArr = [&](uint8_t nt, const std::vector<uint8_t> &nal) {
    hvcc.push_back(uint8_t(0x80u | nt)); hvcc.push_back(0); hvcc.push_back(1);
    hvcc.push_back(uint8_t(nal.size() >> 8)); hvcc.push_back(uint8_t(nal.size()));
    hvcc.insert(hvcc.end(), nal.begin(), nal.end());
  };
  pushArr(33u, spsHevc); pushArr(34u, ppsHevc);
  codec::Config cfgHevc;
  cfgHevc.clear();
  CHECK(hevc::config(hvcc.data(), uint32_t(hvcc.size()), cfgHevc.hevc));
  cfgHevc.syncHevcInPlace();
  CHECK(cfgHevc.width == 7680u && cfgHevc.height == 4320u && cfgHevc.bitDepth == 10u);
  CHECK(cfgHevc.hfiProfile() == 2u && cfgHevc.hfiLevel() == 10u);

  const auto p10 = direct::attributesFor(7680u, 4320u, 7680u, 4320u, 10u);
  CHECK(p10.expectedRawBytes == session::p010Bytes(7680u, 4320u));
  CHECK(p10.expectedRawBytes <= vsmmu::kZcSlotStride8K);
  vtcontract::Surface surf{};
  surf.base = 4096u;
  surf.id = 99u;
  surf.format = vtwire::cc("x420");
  surf.planes = 2u;
  surf.plane[0] = {7680u, 4320u, 4096u, p10.expectedStride, 0u};
  surf.plane[1] = {3840u, 2160u, 4096u + p10.expectedUvOffset, p10.expectedStride, 0u};
  surf.size = 4096u + p10.expectedRawBytes;
  CHECK(surf.size <= vtcontract::kMaxSurfaceBytes && vtcontract::surface(surf, 7680u, 4320u));

  // vtcontract::format() accepts 8K avc1/hvc1 and rejects 8K av01/vp09.
  auto wrapExt = [&](uint32_t extType, const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> out(8u + payload.size());
    vtwire::put32(out.data(), uint32_t(out.size()));
    vtwire::put32(out.data() + 4u, extType);
    memcpy(out.data() + 8u, payload.data(), payload.size());
    return out;
  };
  auto extAvc = wrapExt(vtwire::cc("avcC"), avcc);
  vtwire::ImageDescription dAvc{vtwire::cc("avc1"), 7680u, 4320u, extAvc.data(), uint32_t(extAvc.size())};
  vtcontract::FormatReport rep;
  CHECK(vtcontract::format(dAvc, &rep, &cfgAvc));
  auto extHevc = wrapExt(vtwire::cc("hvcC"), hvcc);
  vtwire::ImageDescription dHevc{vtwire::cc("hvc1"), 7680u, 4320u, extHevc.data(), uint32_t(extHevc.size())};
  CHECK(vtcontract::format(dHevc, &rep, &cfgHevc));
  const std::vector<uint8_t> av1c{0x81u, 0x10u, 0x0cu, 0x00u};
  auto extAv1 = wrapExt(vtwire::cc("av1C"), av1c);
  vtwire::ImageDescription dAv1{vtwire::cc("av01"), 7680u, 4320u, extAv1.data(), uint32_t(extAv1.size())};
  CHECK(!vtcontract::format(dAv1, &rep));

  // 8K30 FrameClock defaults to 30 fps (33333 us).
  cadence::FrameClock clk8k;
  clk8k.init(7680u, 4320u);
  CHECK(clk8k.targetIntervalUs == cadence::kDefault30Us && clk8k.highRate);
}

std::vector<uint8_t> makeAv1ReducedSeqObu(uint32_t w, uint32_t h, uint32_t level, bool highBd,
                                         bool stillPicture = true, bool superres = false)
{
  std::vector<uint8_t> payload(7, 0);
  unsigned bitPos = 0;
  auto pushBits = [&](uint32_t val, unsigned bits) {
    for (unsigned i = 0; i < bits; ++i) {
      const unsigned b = (val >> (bits - 1u - i)) & 1u;
      if (b) payload[bitPos >> 3] |= uint8_t(1u << (7u - (bitPos & 7u)));
      ++bitPos;
    }
  };
  pushBits(0u, 3);      // seq_profile = 0 (Main / Main10)
  pushBits(stillPicture ? 1u : 0u, 1); // still_picture (must be 1 when reduced_still_picture_header=1)
  pushBits(1u, 1);      // reduced_still_picture_header = 1
  pushBits(level, 5);   // seq_level_idx[0]
  pushBits(11u, 4);     // frame_width_bits_minus_1 = 11 -> 12 bits
  pushBits(11u, 4);     // frame_height_bits_minus_1 = 11 -> 12 bits
  pushBits(w - 1u, 12); // max_frame_width_minus_1
  pushBits(h - 1u, 12); // max_frame_height_minus_1
  pushBits(1u, 1);      // use_128x128_superblock = 1
  pushBits(0u, 1);      // enable_filter_intra
  pushBits(0u, 1);      // enable_intra_edge_filter
  pushBits(superres ? 1u : 0u, 1); // enable_superres
  pushBits(1u, 1);      // enable_cdef
  pushBits(0u, 1);      // enable_restoration
  pushBits(highBd ? 1u : 0u, 1); // high_bitdepth
  pushBits(0u, 1);      // mono_chrome = 0
  std::vector<uint8_t> obu{0x0au, uint8_t(payload.size())}; // OBU_SEQUENCE_HEADER + size
  obu.insert(obu.end(), payload.begin(), payload.end());
  return obu;
}

void testAv1Main10AndVp9Profiles()
{
  using namespace pianovideo;

  // 1. AV1 Main 8-bit & Main10 10-bit av1C + sequence header bitDepth cross-check.
  const auto seq8 = makeAv1ReducedSeqObu(3840u, 2160u, 13u, false);
  const auto seq10 = makeAv1ReducedSeqObu(3840u, 2160u, 13u, true);
  std::vector<uint8_t> av1c8{0x81u, 13u, 0x0cu, 0x00u};
  av1c8.insert(av1c8.end(), seq8.begin(), seq8.end());
  std::vector<uint8_t> av1c10{0x81u, 13u, 0x4cu, 0x00u}; // high_bitdepth=1, twelve_bit=0
  av1c10.insert(av1c10.end(), seq10.begin(), seq10.end());

  av1::Config ac8, ac10;
  CHECK(av1::config(av1c8.data(), uint32_t(av1c8.size()), 3840u, 2160u, ac8));
  CHECK(ac8.valid() && ac8.bitDepth == 8u && ac8.hfiProfile() == 0u && ac8.hfiLevel() == 13u);
  CHECK(av1::config(av1c10.data(), uint32_t(av1c10.size()), 3840u, 2160u, ac10));
  CHECK(ac10.valid() && ac10.bitDepth == 10u && ac10.hfiProfile() == 0u && ac10.hfiLevel() == 13u);
  CHECK(!ac8.same(ac10));

  // Mismatched av1C high_bitdepth vs embedded sequence header bitDepth must fail.
  std::vector<uint8_t> badMismatch{0x81u, 13u, 0x4cu, 0x00u};
  badMismatch.insert(badMismatch.end(), seq8.begin(), seq8.end());
  av1::Config acBad;
  CHECK(!av1::config(badMismatch.data(), uint32_t(badMismatch.size()), 3840u, 2160u, acBad));
  const std::vector<uint8_t> av1c12{0x81u, 13u, 0x6cu, 0x00u}; // twelve_bit=1 rejected
  CHECK(!av1::config(av1c12.data(), uint32_t(av1c12.size()), 1920u, 1080u, acBad));

  // AV1 level=31 maps cleanly to HFI level 13 (L5.1) for Iris firmware.
  std::vector<uint8_t> av1cLvl31{0x81u, 31u, 0x4cu, 0x00u};
  av1cLvl31.insert(av1cLvl31.end(), seq10.begin(), seq10.end());
  CHECK(av1::config(av1cLvl31.data(), uint32_t(av1cLvl31.size()), 3840u, 2160u, acBad) && acBad.hfiLevel() == 13u);

  // AV1 accessUnit accepts matching 10-bit keyframe and rejects inline sequence header bitDepth mismatch.
  const std::vector<uint8_t> keyFrameObu{0x32u, 0x04u, 0x10u, 0x00u, 0x00u, 0x00u}; // OBU_FRAME, KEY_FRAME=0
  std::vector<uint8_t> au10 = seq10;
  au10.insert(au10.end(), keyFrameObu.begin(), keyFrameObu.end());
  av1::Picture apic{};
  CHECK(av1::accessUnit(au10.data(), uint32_t(au10.size()), ac10, &apic) && apic.keyframe && apic.hasSeqHdr);
  std::vector<uint8_t> auBad = seq8;
  auBad.insert(auBad.end(), keyFrameObu.begin(), keyFrameObu.end());
  CHECK(!av1::accessUnit(auBad.data(), uint32_t(auBad.size()), ac10, &apic));

  // DecodeControls allowAv110Bit gating + 4K AV1 Main10 N=11 within 448 MiB budget.
  controls::DecodeControls ctl;
  CHECK(ctl.allowAv110Bit);
  auto rAv1_10 = controls::evaluate(ctl, {session::Codec::Av1, 3840u, 2160u, 10u, 11u, false, true});
  CHECK(rAv1_10.verdict == controls::Verdict::Admit && rAv1_10.vtStatus == 0);
  CHECK(rAv1_10.geom.dpbCount == 11u && rAv1_10.geom.peakWiredBytes <= geometry::kMuyuDirectSessionCapBytes);
  ctl.allowAv110Bit = false;
  auto rAv1No10 = controls::evaluate(ctl, {session::Codec::Av1, 3840u, 2160u, 10u, 11u, false, true});
  CHECK(rAv1No10.verdict == controls::Verdict::UnsupportedBitDepth && rAv1No10.vtStatus == -12910);

  // 2. VP9 Profile 0 (8-bit) & Profile 2 (10-bit) across all 3 vpcC formats, WebKit L1.0->L5.1 quirk & superframes.
  const uint8_t fullBox8[12] = {1, 0, 0, 0, 0, 51, 0x80, 1, 1, 1, 0, 0};
  const uint8_t raw8[8]      = {0, 51, 0x80, 1, 1, 1, 0, 0};
  const uint8_t unpacked20[20] = {1, 2, 10, 10, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}; // WebKit L1.0 (10), prof 2, 10-bit
  const uint8_t unpacked12[12] = {0, 0, 51, 8, 0, 1, 1, 1, 0, 0, 0, 0};

  vp9::Config vc{};
  CHECK(vp9::config(fullBox8, sizeof fullBox8, 1920u, 1080u, vc) && vc.profile == 0u && vc.bitDepth == 8u && vc.hfiLevel() == 9u);
  CHECK(vp9::config(raw8, sizeof raw8, 1920u, 1080u, vc) && vc.profile == 0u && vc.bitDepth == 8u && vc.hfiLevel() == 9u);
  CHECK(vp9::config(unpacked12, sizeof unpacked12, 1920u, 1080u, vc) && vc.profile == 0u && vc.bitDepth == 8u && vc.hfiLevel() == 9u);
  CHECK(vp9::config(unpacked20, sizeof unpacked20, 3840u, 2160u, vc));
  CHECK(vc.profile == 2u && vc.bitDepth == 10u && vc.hfiLevel() == 9u); // WebKit L1.0 UHD promoted to L5.1 (9)

  // 1-byte show_existing_frame (b0 = 10_0_1_1_000 = 0x98 for profile 2, show_existing=1).
  const uint8_t showExistingP2[1] = {0x98u};
  vp9::Picture vpic{};
  CHECK(vp9::accessUnit(showExistingP2, sizeof showExistingP2, vc, &vpic) && vpic.showExisting && !vpic.keyframe && vpic.decodeFrames == 0u);

  // 2-frame Profile 2 superframe (inter frame 2B + key frame 2B, index marker 0xc1 = 2 frames, 1-byte sizes).
  const uint8_t p2Sf[] = {0x94u, 0x00u, 0x90u, 0x00u, 0xc1u, 2u, 2u, 0xc1u};
  CHECK(vp9::accessUnit(p2Sf, sizeof p2Sf, vc, &vpic) && vpic.keyframe && vpic.decodeFrames == 2u);

  // Malformed superframe (mismatched trailing marker / truncated frame) rejected cleanly.
  const uint8_t badSfMarker[] = {0x90u, 0x00u, 0x94u, 0x00u, 0xc2u, 2u, 2u, 0xc1u};
  const uint8_t badSfLen[]    = {0x90u, 0x00u, 0x94u, 0x00u, 0xc1u, 3u, 2u, 0xc1u};
  CHECK(!vp9::accessUnit(badSfMarker, sizeof badSfMarker, vc, &vpic));
  CHECK(!vp9::accessUnit(badSfLen, sizeof badSfLen, vc, &vpic));

  // VP9 MaxAu bumped to 12 MiB and UHD level <= 50 promoted to L5.1 (9).
  CHECK(vp9::MaxAu == (12u << 20));
  const uint8_t rawUhdL50[8] = {2, 50, 0xa0, 1, 1, 1, 0, 0};
  CHECK(vp9::config(rawUhdL50, sizeof rawUhdL50, 3840u, 2160u, vc) && vc.hfiLevel() == 9u);
  const uint8_t raw1080L50[8] = {0, 50, 0x80, 1, 1, 1, 0, 0};
  CHECK(vp9::config(raw1080L50, sizeof raw1080L50, 1920u, 1080u, vc) && vc.hfiLevel() == 8u);

  // AV1 reduced_still_picture_header: reject still_picture=0, record superres, treat frame MSB=1 as keyframe,
  // reject 0-byte frame OBU and duplicate SeqHdr in config() and accessUnit().
  const auto badReduced = makeAv1ReducedSeqObu(3840u, 2160u, 13u, true, false, false);
  av1::SeqHdr sh{};
  CHECK(!av1::parseSeqHdr(badReduced.data() + 2, uint32_t(badReduced.size() - 2), sh));
  const auto seqSuperres = makeAv1ReducedSeqObu(3840u, 2160u, 13u, true, true, true);
  CHECK(av1::parseSeqHdr(seqSuperres.data() + 2, uint32_t(seqSuperres.size() - 2), sh) && sh.superres && sh.reduced);
  std::vector<uint8_t> reducedFrameMsb1{0x32u, 0x02u, 0x80u, 0x00u};
  std::vector<uint8_t> auReduced = seq10;
  auReduced.insert(auReduced.end(), reducedFrameMsb1.begin(), reducedFrameMsb1.end());
  CHECK(av1::accessUnit(auReduced.data(), uint32_t(auReduced.size()), ac10, &apic) && apic.keyframe);
  const std::vector<uint8_t> zeroFrameObu{0x32u, 0x00u};
  std::vector<uint8_t> auZero = seq10;
  auZero.insert(auZero.end(), zeroFrameObu.begin(), zeroFrameObu.end());
  CHECK(!av1::accessUnit(auZero.data(), uint32_t(auZero.size()), ac10, &apic));
  std::vector<uint8_t> dupCfg = av1c10;
  dupCfg.insert(dupCfg.end(), seq10.begin(), seq10.end());
  CHECK(!av1::config(dupCfg.data(), uint32_t(dupCfg.size()), 3840u, 2160u, acBad));
  std::vector<uint8_t> dupAuSame = seq10;
  dupAuSame.insert(dupAuSame.end(), seq10.begin(), seq10.end());
  dupAuSame.insert(dupAuSame.end(), keyFrameObu.begin(), keyFrameObu.end());
  CHECK(av1::accessUnit(dupAuSame.data(), uint32_t(dupAuSame.size()), ac10, &apic) && apic.hasSeqHdr && apic.keyframe);
  std::vector<uint8_t> dupAuDiff = seq10;
  dupAuDiff.insert(dupAuDiff.end(), seqSuperres.begin(), seqSuperres.end());
  dupAuDiff.insert(dupAuDiff.end(), keyFrameObu.begin(), keyFrameObu.end());
  CHECK(!av1::accessUnit(dupAuDiff.data(), uint32_t(dupAuDiff.size()), ac10, &apic));

  // AV1 §7.5 OBU order in normalize(): if AU starts with OBU_TEMPORAL_DELIMITER (type 2),
  // insert av1C seqHdr AFTER the TD, NEVER before!
  {
    const std::vector<uint8_t> tdObu{0x12u, 0x00u}; // type=2 (TD), has_size=1, size=0
    std::vector<uint8_t> auWithTd = tdObu;
    auWithTd.insert(auWithTd.end(), keyFrameObu.begin(), keyFrameObu.end());
    std::vector<uint8_t> normOut(256u, 0u);
    const uint32_t normLen = av1::normalize(auWithTd.data(), uint32_t(auWithTd.size()),
                                            normOut.data(), uint32_t(normOut.size()), ac10, true);
    CHECK(normLen == tdObu.size() + seq10.size() + keyFrameObu.size());
    // First OBU MUST remain TD (0x12, 0x00), followed by seq10, followed by keyFrameObu.
    CHECK(std::memcmp(normOut.data(), tdObu.data(), tdObu.size()) == 0);
    CHECK(std::memcmp(normOut.data() + tdObu.size(), seq10.data(), seq10.size()) == 0);
    CHECK(std::memcmp(normOut.data() + tdObu.size() + seq10.size(), keyFrameObu.data(), keyFrameObu.size()) == 0);
    CHECK(av1::normalized(normOut.data(), normLen, ac10, &apic) && apic.hasSeqHdr && apic.keyframe);

    // Without leading TD, seqHdr is still prepended at byte 0.
    const uint32_t noTdLen = av1::normalize(keyFrameObu.data(), uint32_t(keyFrameObu.size()),
                                            normOut.data(), uint32_t(normOut.size()), ac10, true);
    CHECK(noTdLen == seq10.size() + keyFrameObu.size());
    CHECK(std::memcmp(normOut.data(), seq10.data(), seq10.size()) == 0);
    CHECK(std::memcmp(normOut.data() + seq10.size(), keyFrameObu.data(), keyFrameObu.size()) == 0);

    // AU that already contains [TD][seqHdr][frame] is copied verbatim without duplicating seqHdr.
    std::vector<uint8_t> auAlready = tdObu;
    auAlready.insert(auAlready.end(), seq10.begin(), seq10.end());
    auAlready.insert(auAlready.end(), keyFrameObu.begin(), keyFrameObu.end());
    const uint32_t keepLen = av1::normalize(auAlready.data(), uint32_t(auAlready.size()),
                                            normOut.data(), uint32_t(normOut.size()), ac10, true);
    CHECK(keepLen == auAlready.size() && std::memcmp(normOut.data(), auAlready.data(), keepLen) == 0);
  }
}

void testHdr10CicpColorPassthrough()
{
  using namespace pianovideo;

  // 1. HDR10 PQ (BT.2020 primaries=9, PQ transfer=16, BT.2020 matrix=9, limited range):
  {
    const color::Cicp pq{color::kCicpPrimBt2020, color::kCicpXferPq, color::kCicpMatrixBt2020, false, true};
    const uint32_t packed = color::packHfiSignalColorInfo(pq);
    CHECK(packed == 0x01091009u);
    const color::Cicp unpacked = color::unpackHfiSignalColorInfo(packed);
    CHECK(unpacked == pq && color::isHdrTransfer(unpacked.transfer));
    const color::AppleColor ac = color::toAppleColor(unpacked);
    CHECK(ac.valid && !ac.fullRange);
    CHECK(ac.colorPrimaries && std::strcmp(ac.colorPrimaries, "ITU_R_2020") == 0);
    CHECK(ac.transferFunction && std::strcmp(ac.transferFunction, "SMPTE_ST_2084_PQ") == 0);
    CHECK(ac.ycbcrMatrix && std::strcmp(ac.ycbcrMatrix, "ITU_R_2020") == 0);

    const auto attrs = direct::attributesFor(3840u, 2160u, 3840u, 2160u, 10u, &unpacked);
    CHECK(attrs.pixelFormat == 0x78343230u /* 'x420' */);
    CHECK(attrs.transferFunction && std::strcmp(attrs.transferFunction, "SMPTE_ST_2084_PQ") == 0);

    // Verify Dpba IOSurfaceProperties binary plist serialization round-trip.
    vtwire::Plist p;
    const int dict = direct::buildIosurfacePropertiesDict(p, attrs);
    uint8_t bp[512] = {};
    const uint32_t bn = p.write(dict, bp, sizeof bp);
    CHECK(bn > 40u);
    vtenc::BplistReader br;
    CHECK(br.parse(bp, bn));
    bool sawMat = false, sawPrim = false, sawXfer = false;
    CHECK(br.forEachDict(br.topObject, [&](const char *k, uint64_t vRef) {
      char s[64] = {};
      if (!std::strcmp(k, "IOSurfaceYCbCrMatrix") && br.asString(vRef, s, sizeof s))
        sawMat = !std::strcmp(s, "ITU_R_2020");
      else if (!std::strcmp(k, "IOSurfaceColorPrimaries") && br.asString(vRef, s, sizeof s))
        sawPrim = !std::strcmp(s, "ITU_R_2020");
      else if (!std::strcmp(k, "IOSurfaceTransferFunction") && br.asString(vRef, s, sizeof s))
        sawXfer = !std::strcmp(s, "SMPTE_ST_2084_PQ");
      return true;
    }));
    CHECK(sawMat && sawPrim && sawXfer);
  }

  // 2. HLG (BT.2020 primaries=9, HLG transfer=18, BT.2020 matrix=9, full range -> 'xf20'):
  {
    const color::Cicp hlg{color::kCicpPrimBt2020, color::kCicpXferHlg, color::kCicpMatrixBt2020, true, true};
    const uint32_t packed = color::packHfiSignalColorInfo(hlg);
    CHECK(packed == 0x03091209u);
    const color::Cicp unpacked = color::unpackHfiSignalColorInfo(packed);
    CHECK(unpacked == hlg && color::isHdrTransfer(unpacked.transfer));
    const color::AppleColor ac = color::toAppleColor(unpacked);
    CHECK(ac.valid && ac.fullRange);
    CHECK(std::strcmp(ac.transferFunction, "ITU_R_2100_HLG") == 0);
    const auto attrs = direct::attributesFor(3840u, 2160u, 3840u, 2160u, 10u, &unpacked);
    CHECK(attrs.pixelFormat == 0x78663230u /* 'xf20' */);
    // Zero-Copy direct requirements match 'xf20' for 10-bit full range.
    const auto req = direct::requirementsFor(3840u, 2160u, 3840u, 2160u, 0u, 0u, 10u, &unpacked);
    CHECK(req.format == 0x78663230u);
  }

  // 3. Display P3 (primaries=12, sRGB transfer=13, BT.709 matrix=1, full range 8-bit -> '420f'):
  {
    const uint8_t colrNclx[11] = {'n', 'c', 'l', 'x', 0, 12, 0, 13, 0, 1, 0x80u};
    color::Cicp p3{};
    CHECK(color::parseColrAtom(colrNclx, sizeof colrNclx, p3));
    CHECK(p3.valid && p3.primaries == 12u && p3.transfer == 13u && p3.matrix == 1u && p3.fullRange);
    const color::AppleColor ac = color::toAppleColor(p3);
    CHECK(std::strcmp(ac.colorPrimaries, "P3_D65") == 0);
    CHECK(std::strcmp(ac.transferFunction, "IEC_sRGB") == 0);
    CHECK(std::strcmp(ac.ycbcrMatrix, "ITU_R_709_2") == 0);
    const auto attrs = direct::attributesFor(1920u, 1080u, 1920u, 1088u, 8u, &p3);
    CHECK(attrs.pixelFormat == 0x34323066u /* '420f' */);
  }

  // 4. nclc BT.601 limited range & mergeColor() fallback behavior:
  {
    const uint8_t colrNclc[10] = {'n', 'c', 'l', 'c', 0, 6, 0, 6, 0, 6};
    color::Cicp c601{};
    CHECK(color::parseColrAtom(colrNclc, sizeof colrNclc, c601) && !c601.fullRange);
    const color::AppleColor ac601 = color::toAppleColor(c601);
    CHECK(std::strcmp(ac601.colorPrimaries, "SMPTE_C") == 0);
    CHECK(std::strcmp(ac601.ycbcrMatrix, "ITU_R_601_4") == 0);
    CHECK(std::strcmp(ac601.transferFunction, "ITU_R_709_2") == 0);

    // Unspecified bitstream keeps container PQ; described bitstream overrides container.
    const color::Cicp contPq{color::kCicpPrimBt2020, color::kCicpXferPq, color::kCicpMatrixBt2020, false, true};
    const color::Cicp bsUnspec = color::unpackHfiSignalColorInfo(0u);
    CHECK(color::mergeColor(contPq, bsUnspec) == contPq);
    const color::Cicp bsHlg = color::unpackHfiSignalColorInfo(0x01091209u);
    CHECK(color::mergeColor(contPq, bsHlg) == bsHlg);
  }

  // 5. ImageDescription with 'colr' (nclx HDR10 PQ) parsed end-to-end by vtcontract::format():
  {
    const auto sps = makeHevcSps(3840u, 2160u, 153u, 2u, 10u);
    const std::vector<uint8_t> pps{0x44, 0x01, 0xc1, 0x73, 0xd1, 0x89};
    std::vector<uint8_t> hvcc(23, 0);
    hvcc[0] = 1u; hvcc[1] = 0x02u; hvcc[12] = 153u;
    hvcc[16] = 0xfdu; hvcc[17] = 0xfau; hvcc[18] = 0xfau; hvcc[21] = 0x03u; hvcc[22] = 2u;
    auto pushArr = [&](uint8_t nt, const std::vector<uint8_t> &nal) {
      hvcc.push_back(uint8_t(0x80u | nt));
      hvcc.push_back(0); hvcc.push_back(1);
      hvcc.push_back(uint8_t(nal.size() >> 8)); hvcc.push_back(uint8_t(nal.size()));
      hvcc.insert(hvcc.end(), nal.begin(), nal.end());
    };
    pushArr(33u, sps); pushArr(34u, pps);
    std::vector<uint8_t> exts;
    auto pushAtom = [&](uint32_t type, const uint8_t *body, uint32_t sz) {
      const uint32_t total = sz + 8u;
      uint8_t hdr[8] = {uint8_t(total >> 24), uint8_t(total >> 16), uint8_t(total >> 8), uint8_t(total),
                        uint8_t(type >> 24), uint8_t(type >> 16), uint8_t(type >> 8), uint8_t(type)};
      exts.insert(exts.end(), hdr, hdr + 8);
      exts.insert(exts.end(), body, body + sz);
    };
    pushAtom(vtwire::cc("hvcC"), hvcc.data(), uint32_t(hvcc.size()));
    const uint8_t colrPq[11] = {'n', 'c', 'l', 'x', 0, 9, 0, 16, 0, 9, 0x00u};
    pushAtom(vtwire::cc("colr"), colrPq, sizeof colrPq);

    vtwire::ImageDescription desc{};
    desc.codec = vtwire::cc("hvc1");
    desc.width = 3840u; desc.height = 2160u;
    desc.extensions = exts.data(); desc.extensionsSize = uint32_t(exts.size());
    vtcontract::FormatReport rep{};
    codec::Config cfg{};
    CHECK(vtcontract::format(desc, &rep, &cfg));
    CHECK(cfg.bitDepth == 10u && cfg.color.valid);
    CHECK(cfg.color.primaries == color::kCicpPrimBt2020 && cfg.color.transfer == color::kCicpXferPq &&
          cfg.color.matrix == color::kCicpMatrixBt2020 && !cfg.color.fullRange);
  }
}

}  // namespace

int main()
{
  testAvc4K();
  testHevcMain10AndFullParams();
  testHevcRandomAccessAndCancel();
  testTimingAndCadence();
  testDecodeControlsAndVp9Fallback();
  test8KDecodeContracts();
  testAv1Main10AndVp9Profiles();
  testHdr10CicpColorPassthrough();
  if (gFailures) {
    std::printf("PianoVideo VT 4K60 host tests: %d failed\n", gFailures);
    return 1;
  }
  std::printf("PianoVideo VT 4K60 host tests: all passed\n");
  return 0;
}
