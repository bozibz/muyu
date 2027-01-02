// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for VideoEncode.h: sizing/layout, Annex-B -> AVCC/HVCC + avcC/hvcC,
// QuickTime ImageDescription (=fds) round-trip with vtwire::imageDescription, and CMSampleBuffer (=sbf).
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "../VideoEncode.h"
#include "../vt/PianoVideoVTWire.h"
#include "../vt/PianoVideoVTContract.h"
#include "../vt/PianoVideoVTEnc.h"
#include "../vt/PianoVideoAdmission.h"
#include "../VideoStreamState.h"

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

static void testLayout()
{
  namespace enc = pianovideo::encode;
  namespace ses = pianovideo::session;
  CHECK(uint32_t(enc::Codec::Avc) == 2u && uint32_t(enc::Codec::Hevc) == 4u);
  CHECK(enc::kPortNone == 0u && enc::kPortBitstream == 1u && enc::kPortRaw == 2u);
  CHECK(enc::kBufArp == 9u);

  ses::Layout l;
  enc::Config cfg;
  cfg.codec = enc::Codec::Avc;
  cfg.width = 1920;
  cfg.height = 1080;
  CHECK(enc::initEncLayout(l, cfg));
  for (unsigned i = 0; i < enc::kEncSlots; ++i) {
    CHECK(l.find(ses::Raw, i) && l.find(ses::Raw, i)->port == enc::kPortRaw);
    CHECK(l.find(ses::Bitstream, i) && l.find(ses::Bitstream, i)->port == enc::kPortBitstream);
  }
  CHECK(l.find(enc::kBufArp, 0) && l.find(enc::kBufArp, 0)->port == enc::kPortNone &&
        l.find(enc::kBufArp, 0)->capacity == enc::kEncArpBytes);
  CHECK(!l.find(ses::Persist, 0));
  CHECK(l.find(ses::Bin, 0) && l.find(ses::Bin, 0)->port == enc::kPortBitstream &&
        l.find(ses::Bin, 0)->capacity >= 10740224u);
  CHECK(l.find(ses::Comv, 0) && l.find(ses::Comv, 0)->port == enc::kPortBitstream);
  CHECK(l.find(ses::NonComv, 0) && l.find(ses::NonComv, 0)->port == enc::kPortBitstream);
  CHECK(l.find(ses::Line, 0) && l.find(ses::Line, 0)->port == enc::kPortBitstream);
  CHECK(l.find(ses::Dpb, 0) && l.find(ses::Dpb, 0)->port == enc::kPortBitstream &&
        l.find(ses::Dpb, 0)->capacity >= 12636160u && !l.find(ses::Dpb, 1));
  CHECK(l.arenaBytes <= ses::kMaxArenaBytes);

  // 720p BIN sizing meets Iris VPU 3.0 2-pipe minimum.
  cfg.width = 1280;
  cfg.height = 720;
  CHECK(enc::initEncLayout(l, cfg));
  CHECK(l.find(ses::Bin, 0)->capacity >= 4782080u);

  // 4K DCI BIN sizing meets Iris VPU 3.0 2-pipe minimum.
  cfg.codec = enc::Codec::Hevc;
  cfg.width = 4096;
  cfg.height = 2160;
  CHECK(enc::initEncLayout(l, cfg));
  CHECK(l.find(ses::Bin, 0)->capacity >= 45698048u);
  CHECK(l.arenaBytes <= ses::kMaxArenaBytes);

  cfg.width = 64; // below 128 minimum
  CHECK(!enc::initEncLayout(l, cfg));
}

static void testAvcAnnexBAndWire()
{
  // Synthetic Annex-B IDR: start4 + SPS(7) + start4 + PPS(8) + start3 + IDR(5)
  const uint8_t annexB[] = {
      0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, // SPS
      0x00, 0x00, 0x00, 0x01, 0x68, 0xeb, 0xe3, 0xcb,             // PPS
      0x00, 0x00, 0x01,       0x65, 0x88, 0x84, 0x21, 0xa0        // IDR
  };
  uint8_t avcc[256] = {}, cfg[256] = {};
  uint32_t avccLen = 0, cfgLen = 0;
  bool isKey = false;
  CHECK(pianovideo::encode::convertAnnexB(pianovideo::encode::Codec::Avc, annexB, sizeof annexB,
                                          avcc, sizeof avcc, avccLen, cfg, sizeof cfg, cfgLen, isKey));
  CHECK(isKey);
  CHECK(avccLen == 4u + 5u);
  CHECK(vtwire::be32(avcc) == 5u && avcc[4] == 0x65u);
  CHECK(cfgLen > 8u && cfg[0] == 1u && cfg[1] == 0x64u && cfg[2] == 0x00u && cfg[3] == 0x28u);

  uint8_t desc[256] = {};
  const uint32_t dlen = pianovideo::encode::buildImageDescription(
      pianovideo::encode::Codec::Avc, 1920, 1080, cfg, cfgLen, desc, sizeof desc);
  CHECK(dlen == 86u + 8u + cfgLen);
  vtwire::ImageDescription parsed;
  CHECK(vtwire::imageDescription(desc, dlen, parsed));
  CHECK(parsed.codec == vtwire::cc("avc1") && parsed.width == 1920 && parsed.height == 1080);
  vtwire::Atom avcAtom;
  CHECK(vtwire::find(parsed.extensions, parsed.extensionsSize, vtwire::cc("avcC"), avcAtom));
  CHECK(avcAtom.size == cfgLen && !memcmp(avcAtom.body, cfg, cfgLen));

  uint8_t sbf[512] = {};
  const uint32_t sbfLen = pianovideo::encode::buildSampleBuffer(3000, 90000, 3000, 90000, true, avcc, avccLen, sbf, sizeof sbf);
  CHECK(sbfLen > 100u);
  vtwire::Atom sbuf, sdat, nsmp, ssiz, stia;
  CHECK(vtwire::find(sbf, sbfLen, vtwire::cc("sbuf"), sbuf));
  CHECK(vtwire::find(sbuf.body, sbuf.size, vtwire::cc("nsmp"), nsmp) && nsmp.size == 4);
  CHECK(vtwire::find(sbuf.body, sbuf.size, vtwire::cc("ssiz"), ssiz) && ssiz.size == 4);
  CHECK(vtwire::find(sbuf.body, sbuf.size, vtwire::cc("stia"), stia) && stia.size == 72);
  CHECK(vtwire::find(sbuf.body, sbuf.size, vtwire::cc("sdat"), sdat) && sdat.size == avccLen && !memcmp(sdat.body, avcc, avccLen));
}

static void testHevcAnnexBAndWire()
{
  const uint8_t annexB[] = {
      0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, // VPS (32)
      0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, // SPS (33)
      0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x72, // PPS (34)
      0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x08  // IDR_W_RADL (19)
  };
  uint8_t hvcc[256] = {}, cfg[256] = {};
  uint32_t hvccLen = 0, cfgLen = 0;
  bool isKey = false;
  CHECK(pianovideo::encode::convertAnnexB(pianovideo::encode::Codec::Hevc, annexB, sizeof annexB,
                                          hvcc, sizeof hvcc, hvccLen, cfg, sizeof cfg, cfgLen, isKey));
  CHECK(isKey && hvccLen == 4u + 4u);
  CHECK(cfgLen == 23u + 3u * (5u + 4u));
  CHECK(cfg[0] == 1u && cfg[22] == 3u);

  uint8_t desc[256] = {};
  const uint32_t dlen = pianovideo::encode::buildImageDescription(
      pianovideo::encode::Codec::Hevc, 1280, 720, cfg, cfgLen, desc, sizeof desc);
  vtwire::ImageDescription parsed;
  CHECK(vtwire::imageDescription(desc, dlen, parsed));
  CHECK(parsed.codec == vtwire::cc("hvc1") && parsed.width == 1280 && parsed.height == 720);
  vtwire::Atom hvcAtom;
  CHECK(vtwire::find(parsed.extensions, parsed.extensionsSize, vtwire::cc("hvcC"), hvcAtom));
  CHECK(hvcAtom.size == cfgLen);

  // Portrait 4K & DCI 4K encode layouts + real PTL level extraction into hvcC
  pianovideo::session::Layout lp;
  pianovideo::encode::Config cp;
  cp.codec = pianovideo::encode::Codec::Hevc;
  cp.width = 2160; cp.height = 3840;
  CHECK(pianovideo::encode::initEncLayout(lp, cp));
  cp.width = 4096; cp.height = 2160;
  CHECK(pianovideo::encode::initEncLayout(lp, cp));
  const uint8_t spsFull[] = {
      0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
      0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 153u,
      0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x72,
      0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x08
  };
  CHECK(pianovideo::encode::convertAnnexB(pianovideo::encode::Codec::Hevc, spsFull, sizeof spsFull,
                                          hvcc, sizeof hvcc, hvccLen, cfg, sizeof cfg, cfgLen, isKey));
  CHECK(cfg[12] == 153u);
}

static void test4KQueueSizingAndBufferReuse()
{
  // 1. Reply queue must be 8 MiB (old 256 KiB silently dropped 4K IDR keyframes).
  namespace vtc = pianovideo::vtcontract;
  CHECK(vtc::kReplyQueueBytes == 8u * 1024u * 1024u);
  CHECK(vtc::kMaxEncSampleBytes >= 4u * 1024u * 1024u);
  const uint32_t idr4K = 3u * 1024u * 1024u; // typical 3 MiB 4K IDR keyframe
  const uint32_t idr4KMsg = vtc::kEncMsgOverheadBytes + vtc::kEncSbfOverheadBytes + idr4K;
  CHECK(!vtc::encReplyFitsQueue(idr4KMsg, 256u * 1024u)); // old 256 KiB queue would drop 4K IDR
  CHECK(vtc::encReplyFitsQueue(idr4KMsg));
  const uint32_t maxMsg = vtc::kEncMsgOverheadBytes + vtc::kEncSbfOverheadBytes + vtc::kMaxEncSampleBytes;
  CHECK(vtc::encReplyFitsQueue(maxMsg));
  CHECK(!vtc::encReplyFitsQueue(vtc::kReplyQueueBytes)); // no framing headroom

  // 2. SPI 174 wait replaces 1000 Hz (1 ms) polling when IRQ is armed; safe fallback when disarmed.
  CHECK(pianovideo::encode::encWaitMs(true) >= 10u);
  CHECK(pianovideo::encode::encWaitMs(false) >= 1u && pianovideo::encode::encWaitMs(false) < pianovideo::encode::encWaitMs(true));

  // 3. ReusableBuffer allocates once across 60 steady frames, grows once for a larger 4K IDR, and releases cleanly.
  struct Pool {
    uint32_t allocCalls = 0, freeCalls = 0;
    uint64_t liveBytes = 0;
  } pool;
  auto allocFn = [&](uint32_t n) -> uint8_t * {
    ++pool.allocCalls;
    pool.liveBytes += n;
    return new uint8_t[n];
  };
  auto freeFn = [&](uint8_t *p, uint32_t n) {
    ++pool.freeCalls;
    pool.liveBytes -= n;
    delete[] p;
  };
  pianovideo::encode::ReusableBuffer rb;
  CHECK(rb.ensure(vtc::kDefaultEncAvccBytes, vtc::kMaxEncSampleBytes, allocFn, freeFn));
  uint8_t *firstPtr = rb.data;
  for (unsigned i = 0; i < 60u; ++i) {
    const uint32_t sz = (i % 30u == 0u) ? (3u << 20) : (128u << 10);
    CHECK(rb.ensure(sz, vtc::kMaxEncSampleBytes, allocFn, freeFn));
    CHECK(rb.data == firstPtr);
  }
  CHECK(rb.allocs == 1u && rb.reuses == 60u && rb.grows == 0u && pool.allocCalls == 1u);
  // Larger 5 MiB 4K IDR grows once and reuses thereafter.
  CHECK(rb.ensure(5u << 20, vtc::kMaxEncSampleBytes, allocFn, freeFn));
  uint8_t *grownPtr = rb.data;
  CHECK(rb.allocs == 2u && rb.grows == 1u && pool.allocCalls == 2u && pool.freeCalls == 1u);
  CHECK(rb.ensure(5u << 20, vtc::kMaxEncSampleBytes, allocFn, freeFn) && rb.data == grownPtr);
  CHECK(rb.reuses == 61u);
  // Over-cap rejected without leaking or clobbering existing buffer.
  CHECK(!rb.ensure(vtc::kMaxEncSampleBytes + 4096u, vtc::kMaxEncSampleBytes, allocFn, freeFn));
  CHECK(rb.data == grownPtr);
  rb.release(freeFn);
  CHECK(rb.data == nullptr && pool.liveBytes == 0u && pool.allocCalls == pool.freeCalls);
}

static void testEncoderCacheMaintenanceGating()
{
  struct CoherentHw {
    uint32_t cleans = 0;
    uint64_t cleanedBytes = 0;
    bool coherent = true;
    bool dmaCoherent() const { return coherent; }
    void cleanToPoc(const void *, uint64_t bytes) { ++cleans; cleanedBytes += bytes; }
  };
  struct LegacyHw {
    uint32_t cleans = 0;
    uint64_t cleanedBytes = 0;
    void cleanToPoc(const void *, uint64_t bytes) { ++cleans; cleanedBytes += bytes; }
  };

  uint8_t dummy[4096] = {};
  CoherentHw ch;
  ch.coherent = true;
  pianovideo::encode::cleanDmaRangeIfNonCoherent(ch, dummy, sizeof dummy);
  CHECK(ch.cleans == 0u && ch.cleanedBytes == 0u); // coherent skips redundant DC CIVAC

  ch.coherent = false;
  pianovideo::encode::cleanDmaRangeIfNonCoherent(ch, dummy, sizeof dummy);
  CHECK(ch.cleans == 1u && ch.cleanedBytes == sizeof dummy); // non-coherent cleans full encoder DMA range

  LegacyHw lh;
  pianovideo::encode::cleanDmaRangeIfNonCoherent(lh, dummy, sizeof dummy);
  CHECK(lh.cleans == 1u && lh.cleanedBytes == sizeof dummy); // unknown coherence cleans conservatively
}

static void testVtInventoryAndEncWire()
{
  namespace vte = pianovideo::vtenc;
  using namespace vtwire;

  // 1. Decoder inventory with all 4 codecs (AVC, HEVC, AV1, VP9) fits cleanly in kDecoderReplyBytes (3072).
  {
    Plist p;
    int entries[4] = {};
    unsigned count = 0;
    vte::buildDecoderInventory(p, true, true, entries, count);
    CHECK(count == 4u && p.ok());
    const int list = p.array(entries, count);
    uint8_t buf[vte::kDecoderReplyBytes] = {};
    uint8_t uuid[16] = {};
    Writer w(buf, sizeof buf);
    w.header(cc("decs"), FlagReply, uuid, 7);
    w.plist(cc(",dec"), p, list);
    w.u32(cc(",ver"), 6);
    CHECK(w.ok() && w.size() < vte::kDecoderReplyBytes);
    Param decP;
    CHECK(param(buf, w.size(), cc(",dec"), decP) && decP.type == cc("=pls"));
    vte::BplistReader br;
    CHECK(br.parse(decP.value, decP.size) && br.numObjects <= 160u);
    uint64_t off = 0;
    CHECK(br.objectOffset(br.topObject, off) && (br.data[off] & 0xf0u) == 0xa0u && (br.data[off] & 0x0fu) == 4u);
  }

  // 2. Encoder inventory uses integer FourCC VTCodecType + VTCodecName (macOS 27.3 format).
  {
    Plist p;
    int entries[2] = {
      vte::buildEncoderInventoryEntry(p, false),
      vte::buildEncoderInventoryEntry(p, true),
    };
    const int list = p.array(entries, 2);
    CHECK(p.ok());
    uint8_t buf[vte::kDecoderReplyBytes] = {};
    uint8_t uuid[16] = {};
    Writer w(buf, sizeof buf);
    w.header(cc("encs"), FlagReply, uuid, 8);
    w.plist(cc(",enc"), p, list);
    w.u32(cc(",ver"), 6);
    CHECK(w.ok() && w.size() < 1024u);
    Param encP;
    CHECK(param(buf, w.size(), cc(",enc"), encP) && encP.type == cc("=pls"));
    vte::BplistReader br;
    CHECK(br.parse(encP.value, encP.size));
    uint64_t arrOff = 0;
    CHECK(br.objectOffset(br.topObject, arrOff) && (br.data[arrOff] & 0x0fu) == 2u);
    for (unsigned i = 0; i < 2; ++i) {
      uint64_t dictRef = 0;
      CHECK(br.readRef(arrOff + 1 + i * br.refSize, dictRef));
      bool sawId = false, sawName = false, sawCodecName = false, sawCodecType = false, sawRating = false;
      CHECK(br.forEachDict(dictRef, [&](const char *k, uint64_t vRef) {
        char s[96] = {};
        int64_t iv = 0;
        if (!strcmp(k, "CMClassImplementationID") && br.asString(vRef, s, sizeof s)) {
          sawId = !strcmp(s, i ? vte::kHevcEncoderId : vte::kAvcEncoderId);
        } else if (!strcmp(k, "CMClassImplementationName") && br.asString(vRef, s, sizeof s)) {
          sawName = (s[0] != '\0');
        } else if (!strcmp(k, "VTCodecName") && br.asString(vRef, s, sizeof s)) {
          sawCodecName = !strcmp(s, i ? "HEVC" : "H.264");
        } else if (!strcmp(k, "VTCodecType") && br.asNumber(vRef, iv)) {
          sawCodecType = (uint32_t(iv) == cc(i ? "hvc1" : "avc1"));
        } else if (!strcmp(k, "VTRating") && br.asNumber(vRef, iv)) {
          sawRating = (iv == 400);
        }
        return true;
      }));
      CHECK(sawId && sawName && sawCodecName && sawCodecType && sawRating);
    }
  }

  // 3. +enc matching accepts ,cid only, ,cod only, or matching pair, and rejects conflicts.
  {
    auto mkOpen = [](const char *cid, uint32_t cod, bool withCod) {
      uint8_t uuid[16] = {};
      std::vector<uint8_t> out(512);
      Writer w(out.data(), uint32_t(out.size()));
      w.header(cc("+enc"), FlagRequest, uuid, 1);
      if (cid) {
        Plist p;
        const int top = p.string(cid);
        w.plist(cc(",cid"), p, top);
      }
      if (withCod) w.s32(cc(",cod"), int32_t(cod));
      out.resize(w.size());
      return out;
    };
    bool isHevc = false;
    uint32_t fc = 0;
    auto m1 = mkOpen(vte::kAvcEncoderId, 0, false);
    CHECK(vte::matchEncOpenCodec(m1.data(), uint32_t(m1.size()), isHevc, fc) && !isHevc && fc == cc("avc1"));
    auto m2 = mkOpen(vte::kHevcEncoderId, 0, false);
    CHECK(vte::matchEncOpenCodec(m2.data(), uint32_t(m2.size()), isHevc, fc) && isHevc && fc == cc("hvc1"));
    auto m3 = mkOpen(nullptr, cc("hev1"), true);
    CHECK(vte::matchEncOpenCodec(m3.data(), uint32_t(m3.size()), isHevc, fc) && isHevc && fc == cc("hev1"));
    auto m4 = mkOpen(vte::kHevcEncoderId, cc("hvc1"), true);
    CHECK(vte::matchEncOpenCodec(m4.data(), uint32_t(m4.size()), isHevc, fc) && isHevc && fc == cc("hvc1"));
    auto mBad1 = mkOpen(vte::kAvcEncoderId, cc("hvc1"), true);
    CHECK(!vte::matchEncOpenCodec(mBad1.data(), uint32_t(mBad1.size()), isHevc, fc));
    auto mBad2 = mkOpen("com.example.other", 0, false);
    CHECK(!vte::matchEncOpenCodec(mBad2.data(), uint32_t(mBad2.size()), isHevc, fc));
  }

  // 4. IEEE754 pure-integer conversion (30.0f / 60.0d / NaN).
  {
    int64_t out = 0;
    CHECK(vte::ieee754ToInt64(0x41f00000u, false, out) && out == 30);
    CHECK(vte::ieee754ToInt64(0x404e000000000000ull, true, out) && out == 60);
    CHECK(!vte::ieee754ToInt64(0x7fc00000u, false, out));
  }

  // 5. Epba attributes advertise 420v/420f, BytesPerRowAlignment=16, no PlaneAlignment.
  {
    Plist p;
    const int top = vte::buildEpbaAttributes(p, 1920, 1080);
    uint8_t bp[512] = {};
    const uint32_t bn = p.write(top, bp, sizeof bp);
    CHECK(bn > 40u);
    vte::BplistReader br;
    CHECK(br.parse(bp, bn));
    bool sawAlign = false, sawPlaneAlign = false;
    br.forEachDict(br.topObject, [&](const char *k, uint64_t vRef) {
      int64_t iv = 0;
      if (!strcmp(k, "BytesPerRowAlignment") && br.asNumber(vRef, iv)) sawAlign = (iv == 16);
      if (!strcmp(k, "PlaneAlignment")) sawPlaneAlign = true;
      return true;
    });
    CHECK(sawAlign && !sawPlaneAlign);
  }

  // 6. Efds carries ,ext (=pls) with FormatName and SampleDescriptionExtensionAtoms.
  {
    Plist p;
    uint8_t uuid[16] = {1, 2, 3, 4}, cfg[12] = {1, 100, 0, 41, 0xff, 0xe1, 0, 2, 0x67, 0x64, 1, 0};
    uint8_t msg[1024] = {};
    const uint32_t mn = vte::buildEfdsMessage(p, uuid, 42, 1920, 1080, false, cfg, sizeof cfg, msg, sizeof msg);
    CHECK(mn > HeaderBytes && pianovideo::vtcontract::message(msg, mn));
    Param extP;
    CHECK(param(msg, mn, cc(",ext"), extP) && extP.type == cc("=pls"));
    vte::BplistReader br;
    CHECK(br.parse(extP.value, extP.size));
    bool sawFmtName = false, sawAtoms = false;
    br.forEachDict(br.topObject, [&](const char *k, uint64_t vRef) {
      char s[32] = {};
      if (!strcmp(k, "FormatName") && br.asString(vRef, s, sizeof s)) sawFmtName = !strcmp(s, "H.264");
      if (!strcmp(k, "SampleDescriptionExtensionAtoms")) sawAtoms = true;
      return true;
    });
    CHECK(sawFmtName && sawAtoms);
  }

  // 7. buildSampleBufferV2 + emitEemtFragmented round-trip across 16 KiB chunks.
  {
    std::vector<uint8_t> avcc(40000, 0x5a);
    uint8_t cfg[8] = {1, 0x64, 0x00, 0x28, 0xff, 0xe1, 0, 0};
    std::vector<uint8_t> sbf(avcc.size() + 2048);
    const uint32_t sbfLen = vte::buildSampleBufferV2(
        3000, 90000, 3000, 90000, true, false, 3840, 2160,
        cfg, sizeof cfg, avcc.data(), uint32_t(avcc.size()), sbf.data(), uint32_t(sbf.size()));
    CHECK(sbfLen > avcc.size());
    Atom sbuf, opts, stia, sdat, nsmp, ssiz, fdsc, sary;
    CHECK(find(sbf.data(), sbfLen, cc("sbuf"), sbuf));
    CHECK(find(sbuf.body, sbuf.size, cc("opts"), opts) && opts.size == 24);
    CHECK(find(sbuf.body, sbuf.size, cc("stia"), stia) && stia.size == 72);
    CHECK(find(sbuf.body, sbuf.size, cc("sdat"), sdat) && sdat.size == avcc.size());
    CHECK(find(sbuf.body, sbuf.size, cc("nsmp"), nsmp) && nsmp.size == 4);
    CHECK(find(sbuf.body, sbuf.size, cc("ssiz"), ssiz) && ssiz.size == 4);
    CHECK(find(sbuf.body, sbuf.size, cc("fdsc"), fdsc));
    CHECK(find(sbuf.body, sbuf.size, cc("sary"), sary));
    CHECK(!memcmp(stia.body + 48, opts.body, 24)); // dts == pts

    uint8_t uuid[16] = {9, 8, 7, 6};
    uint8_t chunk[vte::kEemtChunkLimit] = {};
    std::vector<uint8_t> reassembled;
    unsigned chunks = 0;
    bool ok = vte::emitEemtFragmented(uuid, 77, 1234, 0, 1, sbf.data(), sbfLen, chunk,
                                      [&](const uint8_t *b, uint32_t n, bool isFinal) {
      Header h;
      if (n > vte::kEemtChunkLimit || !header(b, n, h) || h.type != cc("Eemt")) return false;
      if (isFinal) { if (h.flags != FlagHostRequest || h.request != 77) return false; }
      else { if (h.flags != FlagFragment || h.request != 0) return false; }
      Param sp;
      if (!param(b, n, cc(",sbf"), sp) || sp.type != cc("=sbf")) return false;
      reassembled.insert(reassembled.end(), sp.value, sp.value + sp.size);
      ++chunks;
      return true;
    });
    CHECK(ok && chunks >= 3u && reassembled.size() == sbfLen && !memcmp(reassembled.data(), sbf.data(), sbfLen));
  }
}

struct EncMockHw {
  uint64_t timeUs = 0;
  std::vector<std::string> logs;
  uint64_t nowUs() const { return timeUs; }
  void sleepMs(uint32_t ms) { timeUs += uint64_t(ms) * 1000ull; }
  void barrier() {}
  bool dmaCoherent() const { return true; }
  void note(const char *fmt, ...)
  {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logs.emplace_back(buf);
  }
};

struct EncMockOps {
  uint32_t rd(uint64_t) { return 0; }
};

struct EncMockDma {
  std::vector<uint8_t> storage;
  uint8_t *arena = nullptr;
};

struct EncMockOwner {
  EncMockHw hw;
  EncMockOps ops;
  EncMockDma dma;
  std::vector<uint32_t> ucWords;
  pianovideo::hfi::Mem mem;
  pianovideo::hfi::Ids ids;
  pianovideo::vsmmu::Plan plan;
  pianovideo::session::Layout layout;
  uint32_t tx[pianovideo::hfi::kBufferWords] = {};
  uint32_t rx[pianovideo::hfi::kBufferWords] = {};

  struct SentPkt {
    uint32_t headerSid = 0, type = 0, flags = 0, payloadInfo = 0, port = 0;
    std::vector<uint32_t> data;
  };
  std::vector<SentPkt> sent;
  std::vector<uint32_t> stopPorts;
  bool failStartBs = false;
  uint32_t failStartPayload0 = 0xdeadbeefu;
  unsigned bsQueuedBeforeStartAck = 0, bsQueuedAfterStartAck = 0;
  bool gotStartRaw = false, gotStartBs = false;
  bool sawSubscribe = false;
  bool gotOpen = false;
  uint32_t activeSid = 0;
  uint32_t picTypePort = pianovideo::encode::kPortBitstream;

  EncMockOwner() : ucWords(pianovideo::kUcBytes / 4u, 0u)
  {
    mem.uc = ucWords.data();
    mem.iova = pianovideo::kIovaBase;
    pianovideo::hfi::initQueues(mem);
  }

  void allocArena()
  {
    dma.storage.assign(layout.arenaBytes, 0u);
    dma.arena = dma.storage.data();
  }

  void postMsg(uint32_t sid, uint32_t type, uint32_t flags, uint32_t port,
               const uint32_t *payload = nullptr, uint32_t words = 0, uint32_t payloadInfo = 0)
  {
    uint32_t msg[pianovideo::hfi::kBufferWords] = {};
    pianovideo::hfi::Ids fwIds;
    pianovideo::hfi::begin(msg, sid, fwIds);
    pianovideo::hfi::add(msg, type, flags, payloadInfo, payload, words, fwIds, port);
    (void)pianovideo::hfi::write(mem, pianovideo::hfi::kMsgq, msg, msg[0], [] {});
  }

  void postBufReply(uint32_t sid, uint32_t port, uint32_t btype, uint32_t idx, uint32_t size,
                    uint32_t dataSize, uint64_t tok, uint32_t bflags, uint32_t picType = 0,
                    uint32_t dataOffset = 0u, bool overrideIova = false, uint32_t customIova = 0u)
  {
    uint32_t msg[pianovideo::hfi::kBufferWords] = {};
    pianovideo::hfi::Ids fwIds;
    pianovideo::hfi::begin(msg, sid, fwIds);
    if (picType) pianovideo::hfi::add(msg, pianovideo::encode::kPropPictureType, 0u, 1u, &picType, 1u, fwIds, picTypePort);
    auto *buf = layout.find(btype, idx);
    const uint32_t iova = overrideIova ? customIova : (buf ? buf->iova() : 0u);
    uint32_t v[16] = {btype, idx, iova, 0, 0, size, dataOffset, dataSize,
                      uint32_t(tok), uint32_t(tok >> 32), bflags, 0, 0, 0, 0, 0};
    pianovideo::hfi::add(msg, pianovideo::encode::CmdBuffers, 1u, 5u, v, 16u, fwIds, port);
    (void)pianovideo::hfi::write(mem, pianovideo::hfi::kMsgq, msg, msg[0], [] {});
  }

  void postDebugMsg(uint32_t level, const char *text)
  {
    const uint32_t textLen = uint32_t(strlen(text));
    const uint32_t pktBytes = (17u + textLen + 1u + 3u) & ~3u;
    uint32_t msg[pianovideo::hfi::kBufferWords] = {};
    msg[0] = pktBytes;
    msg[1] = level;
    uint8_t *dst = reinterpret_cast<uint8_t *>(msg);
    memcpy(dst + 17u, text, textLen);
    (void)pianovideo::hfi::write(mem, pianovideo::hfi::kDbgq, msg, pktBytes, [] {});
  }

  void drainDebug() {}

  int send(uint32_t bytes, const char *)
  {
    namespace enc = pianovideo::encode;
    namespace hfi = pianovideo::hfi;
    CHECK(bytes >= 64u && tx[0] == bytes);
    const uint32_t sid = tx[1];
    const uint32_t pktCount = tx[7];
    uint32_t at = 32u;
    SentPkt firstSp;
    for (uint32_t i = 0; i < pktCount && at + 32u <= bytes; ++i) {
      const uint32_t *p = tx + at / 4u;
      if (p[0] < 32u || (p[0] & 3u) || at + p[0] > bytes) break;
      SentPkt sp;
      sp.headerSid = sid;
      sp.type = p[1];
      sp.flags = p[2];
      sp.payloadInfo = p[3];
      sp.port = p[4];
      const uint32_t words = (p[0] > 32u) ? (p[0] - 32u) / 4u : 0u;
      sp.data.assign(p + 8, p + 8 + words);
      sent.push_back(sp);
      if (i == 0) firstSp = sp;
      if (sp.type == 0x0100000bu) sawSubscribe = true;
      at += p[0];
    }
    const SentPkt &sp = firstSp;

    // Advance CMDQ read pointer to simulate firmware consuming the command.
    (void)hfi::write(mem, hfi::kCmdq, tx, bytes, [] {});
    mem.st(hfi::qhdr(hfi::kCmdq) + hfi::kQRead, mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQWrite));

    if (sp.type == enc::CmdOpen && !sp.data.empty()) {
      gotOpen = true;
      activeSid = sp.data[0];
    } else if (sp.type == enc::CmdBuffers && sp.data.size() == 16u &&
               sp.data[0] == pianovideo::session::Bitstream) {
      if (gotStartRaw && gotStartBs) ++bsQueuedAfterStartAck;
      else ++bsQueuedBeforeStartAck;
    } else if (sp.type == enc::CmdStart) {
      if (sp.port == enc::kPortRaw) {
        gotStartRaw = true;
        postMsg(activeSid, enc::CmdStart, pianovideo::kHfiFwSuccess, enc::kPortRaw);
      } else if (sp.port == enc::kPortBitstream) {
        if (failStartBs) {
          postDebugMsg(0x08u, "enc-start-reject: mock Q2 reason");
          postMsg(activeSid, enc::CmdStart, pianovideo::kHfiFwSessionError, enc::kPortBitstream,
                  &failStartPayload0, 1u, 1u);
        } else {
          gotStartBs = true;
          postMsg(activeSid, enc::CmdStart, pianovideo::kHfiFwSuccess, enc::kPortBitstream);
        }
      }
    } else if (sp.type == enc::CmdDrain) {
      postMsg(activeSid, enc::CmdDrain, pianovideo::kHfiFwSuccess, sp.port);
      postMsg(activeSid, 0x06000006u, 0u, sp.port);
    } else if (sp.type == enc::CmdStop) {
      stopPorts.push_back(sp.port);
      postMsg(activeSid, enc::CmdStop, pianovideo::kHfiFwSuccess, sp.port);
    } else if (sp.type == enc::CmdClose) {
      postMsg(activeSid, enc::CmdClose, pianovideo::kHfiFwSuccess, enc::kPortNone);
    }
    return 0;
  }

  const SentPkt *findProp(uint32_t id, uint32_t port) const
  {
    for (const auto &s : sent)
      if (s.type == id && s.port == port) return &s;
    return nullptr;
  }
};

static void testEncHfiGen2ContractForCodec(pianovideo::encode::Codec codec, uint32_t w, uint32_t h)
{
  namespace enc = pianovideo::encode;
  namespace ses = pianovideo::session;
  const bool isHevc = (codec == enc::Codec::Hevc);
  const uint32_t lcu = isHevc ? 32u : 16u;
  const uint32_t cw = ses::alignUp(w, lcu), ch = ses::alignUp(h, lcu);

  EncMockOwner owner;
  enc::Config cfg;
  cfg.codec = codec;
  cfg.width = w;
  cfg.height = h;
  cfg.bitrate = 6000000u;
  cfg.fps = 30u;
  cfg.gop = 60u;
  CHECK(enc::initEncLayout(owner.layout, cfg));
  owner.allocArena();

  enc::Session<EncMockOwner> s(owner, owner.layout);
  CHECK(s.openAndStart(0x56450011u, cfg) == 0);
  CHECK(owner.gotOpen && !owner.sawSubscribe);
  CHECK(owner.bsQueuedBeforeStartAck == 0u && owner.bsQueuedAfterStartAck == enc::kEncSlots);

  // Verify Q2 debug config (0x0300000a=0, 0x0300000b=0x1c) sent on sid=0 port=0 before CmdOpen.
  static_assert(enc::kDebugLogErrFatalHigh == 0x0000001cu, "FATAL|ERROR|HIGH must be 0x1c");
  CHECK(cfg.diagDbgMask == 0x0000001cu);
  auto *pDbgCfg = owner.findProp(enc::kPropDebugConfig, enc::kPortNone);
  auto *pDbgLvl = owner.findProp(enc::kPropDebugLogLevel, enc::kPortNone);
  CHECK(pDbgCfg && pDbgCfg->headerSid == 0u && pDbgCfg->payloadInfo == enc::kPayloadU32Enum &&
        pDbgCfg->data.size() == 1u && pDbgCfg->data[0] == enc::kDebugConfigDefault);
  CHECK(pDbgLvl && pDbgLvl->headerSid == 0u && pDbgLvl->payloadInfo == enc::kPayloadU32Enum &&
        pDbgLvl->data.size() == 1u && pDbgLvl->data[0] == 0x0000001cu);
  CHECK(owner.sent.size() >= 3u && owner.sent[0].type == enc::kPropDebugConfig &&
        owner.sent[1].type == enc::kPropDebugLogLevel && owner.sent[2].type == enc::CmdOpen);

  // Verify codec ID (2=AVC, 4=HEVC), stage, pipe on port 0.
  auto *pCodec = owner.findProp(enc::kPropCodec, enc::kPortNone);
  CHECK(pCodec && pCodec->payloadInfo == enc::kPayloadU32Enum &&
        pCodec->data.size() == 1u && pCodec->data[0] == (isHevc ? 4u : 2u));
  auto *pStage = owner.findProp(enc::kPropStage, enc::kPortNone);
  auto *pPipe = owner.findProp(enc::kPropPipe, enc::kPortNone);
  const uint32_t expectPipe = enc::autoPipe(codec, w, h);
  CHECK(pStage && pStage->data[0] == 2u && pPipe && pPipe->data[0] == expectPipe);
  if (isHevc && w >= 3840u && h >= 2160u) CHECK(expectPipe == 2u);
  else CHECK(expectPipe == 1u);

  // Verify RAW input port (Port 2) properties.
  auto *pFmt = owner.findProp(enc::kPropColorFormat, enc::kPortRaw);
  auto *pRawRes = owner.findProp(enc::kPropRawResolution, enc::kPortRaw);
  auto *pRawCrop = owner.findProp(enc::kPropCropOffsets, enc::kPortRaw);
  auto *pStride = owner.findProp(enc::kPropLinearStrideScanline, enc::kPortRaw);
  auto *pColor = owner.findProp(enc::kPropSignalColorInfo, enc::kPortRaw);
  auto *pRawHost = owner.findProp(enc::kPropBufHostMaxCount, enc::kPortRaw);
  CHECK(pFmt && pFmt->data[0] == enc::kColorFmtNv12);
  CHECK(pRawRes && pRawRes->payloadInfo == enc::kPayload32Packed && pRawRes->data[0] == ((w << 16) | h));
  CHECK(pRawCrop && pRawCrop->payloadInfo == enc::kPayload64Packed && pRawCrop->data.size() == 2u &&
        pRawCrop->data[0] == 0u && pRawCrop->data[1] == 0u);
  CHECK(pStride && pStride->payloadInfo == enc::kPayload64Packed && pStride->data.size() == 2u);
  CHECK(pColor && pColor->payloadInfo == enc::kPayload32Packed && pColor->data[0] == enc::kColorInfoBt709LimitedDefault);
  CHECK(pRawHost && pRawHost->data[0] == 64u);

  // Verify BITSTREAM output port (Port 1) properties.
  const uint32_t bsCropRB = ((cw - w) << 16) | (ch - h);
  auto *pBsRes = owner.findProp(enc::kPropBitstreamRes, enc::kPortBitstream);
  auto *pBsCrop = owner.findProp(enc::kPropCropOffsets, enc::kPortBitstream);
  auto *pFps = owner.findProp(enc::kPropFrameRate, enc::kPortBitstream);
  auto *pProf = owner.findProp(enc::kPropProfile, enc::kPortBitstream);
  auto *pLvl = owner.findProp(enc::kPropLevel, enc::kPortBitstream);
  auto *pTier = owner.findProp(enc::kPropTier, enc::kPortBitstream);
  auto *pSeq = owner.findProp(enc::kPropSeqHeaderMode, enc::kPortBitstream);
  auto *pRc = owner.findProp(enc::kPropRateControl, enc::kPortBitstream);
  auto *pTdRc = owner.findProp(enc::kPropTimeDeltaRc, enc::kPortBitstream);
  auto *pBr = owner.findProp(enc::kPropTotalBitrate, enc::kPortBitstream);
  auto *pPeak = owner.findProp(enc::kPropTotalPeakBitrate, enc::kPortBitstream);
  auto *pGop = owner.findProp(enc::kPropMaxGopFrames, enc::kPortBitstream);
  auto *pBfr = owner.findProp(enc::kPropMaxBFrames, enc::kPortBitstream);
  auto *pCabac = owner.findProp(enc::kPropCabacSession, enc::kPortBitstream);
  auto *pBsHost = owner.findProp(enc::kPropBufHostMaxCount, enc::kPortBitstream);
  auto *pComvCnt = owner.findProp(enc::kPropComvBufCount, enc::kPortBitstream);
  CHECK(pBsRes && pBsRes->payloadInfo == enc::kPayload32Packed && pBsRes->data[0] == ((cw << 16) | ch));
  CHECK(pBsCrop && pBsCrop->payloadInfo == enc::kPayload64Packed && pBsCrop->data[1] == bsCropRB);
  CHECK(pFps && pFps->payloadInfo == enc::kPayloadQ16 && pFps->data[0] == (30u << 16));
  CHECK(pProf && pProf->data[0] == (isHevc ? 0u : 4u));
  const uint32_t expectedLevel = isHevc ? enc::autoHevcLevel(w, h, cfg.fps) : enc::autoLevel(w, h, cfg.fps);
  CHECK(pLvl && pLvl->data[0] == expectedLevel);
  CHECK(isHevc ? (pTier && pTier->data[0] == 0u) : (pTier == nullptr));
  CHECK(pSeq && pSeq->data[0] == 4u);
  CHECK(pRc && pRc->data[0] == 0u);
  CHECK(pTdRc && pTdRc->data[0] == 0u);
  CHECK(pBr && pBr->data[0] == 6000000u);
  CHECK(pPeak && pPeak->data[0] == 6000000u);
  CHECK(pGop && pGop->data[0] == 59u);
  CHECK(pBfr && pBfr->data[0] == 0u);
  CHECK(isHevc ? (pCabac == nullptr) : (pCabac && pCabac->data[0] == 1u));
  CHECK(pBsHost && pBsHost->data[0] == 64u);
  CHECK(pComvCnt && pComvCnt->data[0] == enc::kEncSlots);

  // Verify ARP (type 9, port 0) and internal buffers (port 1) queued with HostHold (0x200) and capacity.
  unsigned arpCount = 0, intPort1 = 0;
  for (const auto &pkt : owner.sent) {
    if (pkt.type == enc::CmdBuffers && pkt.data.size() == 16u) {
      CHECK(pkt.data[10] == enc::kBufFlagHostHold);
      if (pkt.data[0] == enc::kBufArp) { CHECK(pkt.port == enc::kPortNone); ++arpCount; }
      else if (pkt.data[0] == ses::Bin || pkt.data[0] == ses::Comv || pkt.data[0] == ses::NonComv ||
               pkt.data[0] == ses::Line || pkt.data[0] == ses::Dpb) {
        CHECK(pkt.port == enc::kPortBitstream);
        ++intPort1;
      } else if (pkt.data[0] == ses::Bitstream) {
        CHECK(pkt.port == enc::kPortBitstream);
      }
    }
  }
  CHECK(arpCount == 1u && intPort1 == 5u);

  // Submit frame with forceKey -> must send kPropRequestSyncFrame=2 on kPortRaw (2) and queue Raw on port 2.
  std::vector<uint8_t> y(w * h, 0x10u), uv(w * ((h + 1u) / 2u), 0x80u);
  owner.sent.clear();
  CHECK(s.submit(y.data(), w, uv.data(), w, w, h, 0x1122334455667788ull, true) == 0);
  auto *pKey = owner.findProp(enc::kPropRequestSyncFrame, enc::kPortRaw);
  CHECK(pKey && pKey->data.size() == 1u && pKey->data[0] == enc::kSyncFrameWithPrefixSeqHdr);
  CHECK(!owner.findProp(enc::kPropRequestSyncFrame, enc::kPortBitstream));
  bool sawRawQueue = false;
  for (const auto &pkt : owner.sent)
    if (pkt.type == enc::CmdBuffers && pkt.data[0] == ses::Raw)
      sawRawQueue = (pkt.port == enc::kPortRaw && pkt.data[10] == enc::kBufFlagHostHold && pkt.data[7] == ses::nv12Bytes(cw, ch));
  CHECK(sawRawQueue);

  // Receive pictureType on kPortBitstream (1) + Raw return (port 2) + Bitstream output (port 1).
  owner.postBufReply(0x56450011u, enc::kPortRaw, ses::Raw, 0u, owner.layout.rawCap, 0u, 0u, 0u);
  owner.postBufReply(0x56450011u, enc::kPortBitstream, ses::Bitstream, 0u,
                     owner.layout.find(ses::Bitstream, 0)->capacity, 1024u, 0x1122334455667788ull, 0u, 1u);
  CHECK(s.pump() == 0);
  enc::Session<EncMockOwner>::Output out;
  CHECK(s.popOutput(out) && out.isKey && out.bytes == 1024u && out.token == 0x1122334455667788ull);
  CHECK(s.releaseOutput(out.index) == 0);

  // Wrong-port 0x03000162 (port 2) must be ignored.
  owner.picTypePort = enc::kPortRaw;
  owner.postBufReply(0x56450011u, enc::kPortBitstream, ses::Bitstream, 1u,
                     owner.layout.find(ses::Bitstream, 1)->capacity, 512u, 99ull, 0u, 1u);
  CHECK(s.pump() == 0);
  CHECK(s.popOutput(out) && !out.isKey && out.bytes == 512u && out.token == 99ull);
  CHECK(s.releaseOutput(out.index) == 0);

  // Drain sends CmdDrain on kPortRaw (2), and shutdown stops port 2 BEFORE port 1 then closes port 0.
  owner.sent.clear();
  CHECK(s.beginDrain() == 0 && s.pump() == 0 && s.drainAck && s.drainDone());
  CHECK(owner.findProp(enc::CmdDrain, enc::kPortRaw) != nullptr);
  CHECK(s.shutdown() == 0);
  CHECK(owner.stopPorts.size() == 2u && owner.stopPorts[0] == enc::kPortRaw && owner.stopPorts[1] == enc::kPortBitstream);
  CHECK(s.closed);
}

static void testEncHfiGen2ErrorAndDiag()
{
  namespace enc = pianovideo::encode;
  EncMockOwner owner;
  enc::Config cfg;
  cfg.codec = enc::Codec::Avc;
  cfg.width = 1280;
  cfg.height = 720;
  CHECK(enc::initEncLayout(owner.layout, cfg));
  owner.allocArena();
  owner.failStartBs = true;
  owner.failStartPayload0 = 0xbad00019u;

  enc::Session<EncMockOwner> s(owner, owner.layout);
  CHECK(s.openAndStart(0x56450099u, cfg) == pianovideo::kErrHfi);
  CHECK(s.firstErrorType == enc::CmdStart);
  CHECK(s.firstErrorFlags == pianovideo::kHfiFwSessionError);
  CHECK(s.firstErrorPort == enc::kPortBitstream);
  CHECK(s.firstErrorPayload0 == 0xbad00019u);
  CHECK(owner.bsQueuedBeforeStartAck == 0u && owner.bsQueuedAfterStartAck == 0u);
  bool sawDiagLog = false, sawQ2Text = false;
  for (const auto &line : owner.hw.logs) {
    if (line.find("bad00019") != std::string::npos && line.find("port 1") != std::string::npos)
      sawDiagLog = true;
    if (line.find("enc-start-reject: mock Q2 reason") != std::string::npos)
      sawQ2Text = true;
  }
  CHECK(sawDiagLog && sawQ2Text);
  CHECK(owner.hw.timeUs >= 2000ull); // dumpFwDiag() waited 2 ms and drained Q2 a second time

  // Shutdown after failed bitstream START stops only the ACKed RAW port (2) and then closes cleanly.
  CHECK(s.shutdown() == 0);
  CHECK(owner.stopPorts.size() == 1u && owner.stopPorts[0] == enc::kPortRaw);
  CHECK(s.closed);
}

static void testAutoLevels()
{
  namespace enc = pianovideo::encode;
  // H.264 levels (L3.1=9, L4.0=11, L4.1=12, L4.2=13, L5.0=14, L5.1=15, L5.2=16, L6.0=17)
  CHECK(enc::autoLevel(1280, 720, 30) == 9u);
  CHECK(enc::autoLevel(1920, 1080, 30) == 11u);
  CHECK(enc::autoLevel(1920, 1088, 30) == 11u);
  CHECK(enc::autoLevel(1920, 1080, 60) == 13u);
  CHECK(enc::autoLevel(2048, 1088, 30) == 13u);
  CHECK(enc::autoLevel(3840, 2160, 30) == 15u);
  CHECK(enc::autoLevel(3840, 2160, 60) == 16u);
  CHECK(enc::autoLevel(3840, 2160, 120) == 17u);
  // H.264 High profile bitrate-aware level bumps (Table A-1: 1.25x Main)
  CHECK(enc::autoLevel(1280, 720, 30, 10000000u) == 9u);
  CHECK(enc::autoLevel(1280, 720, 30, 20000000u) == 11u);  // >17.5 Mbps -> L4.0
  CHECK(enc::autoLevel(1920, 1080, 30, 25000000u) == 11u); // ==25 Mbps -> L4.0
  CHECK(enc::autoLevel(1920, 1080, 30, 30000000u) == 12u); // >25 Mbps -> L4.1
  CHECK(enc::autoLevel(1920, 1080, 30, 70000000u) == 14u); // >62.5 Mbps -> L5.0
  CHECK(enc::autoLevel(3840, 2160, 30, 25000000u) == 15u);
  // HEVC levels (L3.1=4, L4.0=5, L4.1=6, L5.0=7, L5.1=8, L5.2=9)
  CHECK(enc::autoHevcLevel(1280, 720, 30) == 4u);
  CHECK(enc::autoHevcLevel(1920, 1080, 30) == 5u);
  CHECK(enc::autoHevcLevel(1920, 1088, 30) == 5u);
  CHECK(enc::autoHevcLevel(1920, 1080, 60) == 6u);
  CHECK(enc::autoHevcLevel(2048, 1088, 30) == 5u);
  CHECK(enc::autoHevcLevel(3840, 2160, 30) == 7u);
  CHECK(enc::autoHevcLevel(3840, 2160, 60) == 8u);
  CHECK(enc::autoHevcLevel(3840, 2160, 120) == 9u);
  // HEVC Main tier bitrate-aware level bumps (Table A.8: 10M/12M/20M/25M/40M/60M)
  CHECK(enc::autoHevcLevel(1280, 720, 30, 10000000u) == 4u);  // ==10 Mbps -> L3.1
  CHECK(enc::autoHevcLevel(1280, 720, 30, 25000000u) == 7u);  // 25 Mbps -> L5.0
  CHECK(enc::autoHevcLevel(1920, 1080, 30, 10000000u) == 5u); // <=12 Mbps -> L4.0
  CHECK(enc::autoHevcLevel(1920, 1080, 30, 15000000u) == 6u); // >12 Mbps -> L4.1
  CHECK(enc::autoHevcLevel(1920, 1080, 30, 25000000u) == 7u); // >20 Mbps -> L5.0
  CHECK(enc::autoHevcLevel(2048, 1088, 30, 25000000u) == 7u); // >20 Mbps -> L5.0
  CHECK(enc::autoHevcLevel(3840, 2160, 30, 25000000u) == 7u); // ==25 Mbps -> L5.0
  CHECK(enc::autoHevcLevel(3840, 2160, 30, 40000000u) == 8u); // >25 Mbps -> L5.1
  CHECK(enc::autoHevcLevel(3840, 2160, 30, 60000000u) == 9u); // >40 Mbps -> L5.2
}

static void testEncDiagOverrides()
{
  namespace enc = pianovideo::encode;
  EncMockOwner owner;
  enc::Config cfg;
  cfg.codec = enc::Codec::Avc;
  cfg.width = 1920;
  cfg.height = 1080;
  cfg.bitrate = 25000000u;
  cfg.fps = 30u;
  cfg.diagPipe = 1u;
  cfg.diagStage = 1u;
  cfg.diagProfile = 2; // Main
  cfg.diagLevel = 12;  // L4.1
  cfg.diagDbgMask = 0x3fu;
  cfg.diagFlags = enc::kEncFlagSkipCabac | enc::kEncFlagSkipPeak | enc::kEncFlagSkipComvCnt |
                  enc::kEncFlagSkipColor | enc::kEncFlagSkipTdRc | enc::kEncFlagUseCbr;
  CHECK(enc::initEncLayout(owner.layout, cfg));
  owner.allocArena();

  enc::Session<EncMockOwner> s(owner, owner.layout);
  CHECK(s.openAndStart(0x564500a1u, cfg) == 0);
  auto *pDbgLvl = owner.findProp(enc::kPropDebugLogLevel, enc::kPortNone);
  auto *pPipe = owner.findProp(enc::kPropPipe, enc::kPortNone);
  auto *pStage = owner.findProp(enc::kPropStage, enc::kPortNone);
  auto *pProf = owner.findProp(enc::kPropProfile, enc::kPortBitstream);
  auto *pLvl = owner.findProp(enc::kPropLevel, enc::kPortBitstream);
  auto *pRc = owner.findProp(enc::kPropRateControl, enc::kPortBitstream);
  CHECK(pDbgLvl && pDbgLvl->data[0] == 0x3fu);
  CHECK(pPipe && pPipe->data[0] == 1u);
  CHECK(pStage && pStage->data[0] == 1u);
  CHECK(pProf && pProf->data[0] == 2u);
  CHECK(pLvl && pLvl->data[0] == 12u);
  CHECK(pRc && pRc->data[0] == enc::kRateControlCbrCfr);
  CHECK(!owner.findProp(enc::kPropCabacSession, enc::kPortBitstream));
  CHECK(!owner.findProp(enc::kPropTotalPeakBitrate, enc::kPortBitstream));
  CHECK(!owner.findProp(enc::kPropComvBufCount, enc::kPortBitstream));
  CHECK(!owner.findProp(enc::kPropSignalColorInfo, enc::kPortRaw));
  CHECK(!owner.findProp(enc::kPropTimeDeltaRc, enc::kPortBitstream));
  CHECK(s.shutdown() == 0);

  // Explicit diagPipe=2 override emits kPropPipe=2 (A/B testing against default pipe=1).
  EncMockOwner ownerPipe2;
  enc::Config p2cfg;
  p2cfg.codec = enc::Codec::Hevc;
  p2cfg.width = 3840;
  p2cfg.height = 2160;
  p2cfg.bitrate = 25000000u;
  p2cfg.fps = 30u;
  p2cfg.diagPipe = 2u;
  CHECK(enc::initEncLayout(ownerPipe2.layout, p2cfg));
  ownerPipe2.allocArena();
  enc::Session<EncMockOwner> sp2(ownerPipe2, ownerPipe2.layout);
  CHECK(sp2.openAndStart(0x564500a3u, p2cfg) == 0);
  auto *p2Pipe = ownerPipe2.findProp(enc::kPropPipe, enc::kPortNone);
  CHECK(p2Pipe && p2Pipe->data[0] == 2u);
  CHECK(sp2.shutdown() == 0);

  // HEVC skip-tier override + bitrate-aware auto-level at 25 Mbps.
  EncMockOwner ownerHevc;
  enc::Config hcfg;
  hcfg.codec = enc::Codec::Hevc;
  hcfg.width = 1920;
  hcfg.height = 1080;
  hcfg.bitrate = 25000000u;
  hcfg.fps = 30u;
  hcfg.diagFlags = enc::kEncFlagSkipTier;
  CHECK(enc::initEncLayout(ownerHevc.layout, hcfg));
  ownerHevc.allocArena();
  enc::Session<EncMockOwner> sh(ownerHevc, ownerHevc.layout);
  CHECK(sh.openAndStart(0x564500a2u, hcfg) == 0);
  auto *hLvl = ownerHevc.findProp(enc::kPropLevel, enc::kPortBitstream);
  CHECK(hLvl && hLvl->data[0] == 7u); // bumped L4.0 -> L5.0 for 25 Mbps
  CHECK(!ownerHevc.findProp(enc::kPropTier, enc::kPortBitstream));
  CHECK(sh.shutdown() == 0);
}

static void testHevc10BitAndAdaptivePipe()
{
  namespace enc = pianovideo::encode;
  namespace ses = pianovideo::session;
  namespace vte = pianovideo::vtenc;

  // 1. Adaptive pipe auto-selection & explicit override.
  CHECK(enc::autoPipe(enc::Codec::Hevc, 3840u, 2160u) == 2u);
  CHECK(enc::autoPipe(enc::Codec::Hevc, 4096u, 2160u) == 2u);
  CHECK(enc::autoPipe(enc::Codec::Hevc, 1920u, 1080u) == 1u);
  CHECK(enc::autoPipe(enc::Codec::Hevc, 1280u, 720u) == 1u);
  CHECK(enc::autoPipe(enc::Codec::Hevc, 2048u, 1088u) == 1u);
  CHECK(enc::autoPipe(enc::Codec::Avc, 3840u, 2160u) == 1u);
  CHECK(enc::autoPipe(enc::Codec::Avc, 4096u, 2160u) == 1u);
  CHECK(enc::autoPipe(enc::Codec::Avc, 1920u, 1080u) == 1u);

  enc::Config ov;
  ov.codec = enc::Codec::Hevc; ov.width = 3840u; ov.height = 2160u;
  ov.diagPipe = 0u; CHECK(enc::resolvePipe(ov) == 2u);
  ov.diagPipe = 1u; CHECK(enc::resolvePipe(ov) == 1u);
  ov.codec = enc::Codec::Avc; ov.diagPipe = 0u; CHECK(enc::resolvePipe(ov) == 1u);
  ov.diagPipe = 2u; CHECK(enc::resolvePipe(ov) == 2u);

  // 2. H.264 10-bit encode must be rejected cleanly by layout and session open.
  {
    ses::Layout badL;
    enc::Config badCfg;
    badCfg.codec = enc::Codec::Avc;
    badCfg.width = 1920u; badCfg.height = 1080u; badCfg.tenBit = true;
    CHECK(!enc::initEncLayout(badL, badCfg));
    EncMockOwner o;
    o.layout.init();
    enc::Session<EncMockOwner> s(o, o.layout);
    CHECK(s.openAndStart(0x564500b0u, badCfg) == -12910);
  }

  // 3. HEVC 10-bit Main10 (x420 / P010) layout, HFI properties, submit rowBytes, and adaptive pipe.
  // Independent golden sizes. SCRATCH_2 is not four decoder output surfaces.
  static_assert(enc::encDpbBytes(1280, 736, true) == 8130560u);
  static_assert(enc::encDpbBytes(1920, 1088, true) == 16879616u);
  static_assert(enc::encDpbBytes(3840, 2176, true) == 67407872u);
  static_assert(enc::encDpbBytes(4096, 2176, true) == 74092544u);
  static_assert(enc::encDpbBytes(3840, 2176, false) == 50434048u);
  static_assert(enc::encDpbBytes(3840, 2176, true, 2) == 101109760u);
  {
    EncMockOwner owner;
    enc::Config cfg;
    cfg.codec = enc::Codec::Hevc;
    cfg.width = 1280u; cfg.height = 720u;
    cfg.tenBit = true;
    cfg.ltrCount = 3;
    CHECK(!enc::initEncLayout(owner.layout, cfg));
    cfg.ltrCount = 2;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    CHECK(owner.layout.dpbCap == 12193792u);
    cfg.ltrCount = 0;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    owner.allocArena();
    enc::Session<EncMockOwner> s(owner, owner.layout);
    CHECK(s.openAndStart(0x564500b2u, cfg) == 0);
    auto *rb = owner.layout.find(ses::Raw, 0);
    CHECK(rb && rb->capacity > 0u);
    if (rb) {
      rb->capacity -= 1u;
      std::vector<uint8_t> plane(1280u * 2u * 720u, 0x40u);
      CHECK(s.submit(plane.data(), 2560u, plane.data(), 2560u, 1280u, 720u, 1, true) != 0);
      CHECK(owner.dma.arena[rb->off] == 0);
      CHECK(owner.dma.arena[rb->off + ses::p010UvOffset(1280u, 736u)] == 0);
    }
  }
  struct Dim { uint32_t w, h; };
  const Dim kDims[] = {{1920u, 1080u}, {3840u, 2160u}};
  for (const Dim &d : kDims) {
    const uint32_t w = d.w, h = d.h;
    const uint32_t cw = ses::alignUp(w, 32u), ch = ses::alignUp(h, 32u);
    EncMockOwner owner;
    enc::Config cfg;
    cfg.codec = enc::Codec::Hevc;
    cfg.width = w; cfg.height = h;
    cfg.bitrate = 25000000u; cfg.fps = 30u; cfg.gop = 30u;
    cfg.tenBit = true;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    CHECK(owner.layout.tenBit);
    CHECK(owner.layout.rawCap == ses::p010Bytes(cw, ch));
    const auto *pool = owner.layout.find(ses::Dpb, 0);
    const auto *raw = owner.layout.find(ses::Raw, 0);
    CHECK(pool && raw && pool->capacity == (w == 3840u ? 67407872u : 16879616u));
    CHECK(pool && raw && pool->off + pool->capacity + 16384u <= raw->off);
    CHECK(owner.layout.dpbCap > ses::dpbTp10UbwcBytes(cw, ch, true) * 4u + 4096u);
    CHECK(owner.layout.arenaBytes <= ses::kMaxArenaBytes);
    owner.allocArena();

    enc::Session<EncMockOwner> s(owner, owner.layout);
    CHECK(s.openAndStart(0x564500b1u, cfg) == 0);
    auto *pFmt = owner.findProp(enc::kPropColorFormat, enc::kPortRaw);
    auto *pDepth = owner.findProp(enc::kPropLumaChromaBitDepth, enc::kPortRaw);
    auto *pStr = owner.findProp(enc::kPropLinearStrideScanline, enc::kPortRaw);
    auto *pProf = owner.findProp(enc::kPropProfile, enc::kPortBitstream);
    auto *pPipe = owner.findProp(enc::kPropPipe, enc::kPortNone);
    const uint32_t expectPixStr = ses::p010Stride(w) / 2u;
    CHECK(pFmt && pFmt->data[0] == enc::kColorFmtP010 && enc::kColorFmtP010 == 3u);
    CHECK(pDepth && pDepth->data[0] == enc::kBitDepth10 && enc::kBitDepth10 == 0x000a000au);
    CHECK(enc::encLineBytes(enc::Codec::Hevc, cw, ch, true) > enc::encLineBytes(enc::Codec::Hevc, cw, ch, false));
    CHECK(enc::encBinBytes(enc::Codec::Hevc, cw, ch, true) > enc::encBinBytes(enc::Codec::Hevc, cw, ch, false));
    CHECK((enc::encLineBytes(enc::Codec::Hevc, cw, ch, true) & 255u) == 0u);
    CHECK((ses::p010Stride(cw) & 255u) == 0u);
    CHECK(pStr && pStr->data.size() == 2u &&
          pStr->data[0] == ((expectPixStr << 16) | ses::p010Scanlines(h)) &&
          pStr->data[1] == ((expectPixStr << 16) | ses::p010UvScanlines(h)));
    CHECK(pProf && pProf->data[0] == 2u); // HEVC Main10 (HFI_HEVC_PROFILE_MAIN10 = 2)
    CHECK(pPipe && pPipe->data[0] == (w >= 3840u ? 2u : 1u));

    // Reject undersized 8-bit stride on a 10-bit session; accept full P010 stride.
    std::vector<uint8_t> y(size_t(w) * 2u * h, 0x40u), uv(size_t(w) * 2u * ((h + 1u) / 2u), 0x80u);
    CHECK(s.submit(y.data(), w, uv.data(), w, w, h, 1ull, true) == -22);
    owner.sent.clear();
    CHECK(s.submit(y.data(), w * 2u, uv.data(), w * 2u, w, h, 2ull, true) == 0);
    bool sawRaw10 = false;
    for (const auto &pkt : owner.sent)
      if (pkt.type == enc::CmdBuffers && pkt.data[0] == ses::Raw)
        sawRaw10 = (pkt.data[7] == ses::p010Bytes(cw, ch));
    CHECK(sawRaw10);
    CHECK(s.shutdown() == 0);
  }

  // 8-bit encode sends HFI_PROP_LUMA_CHROMA_BIT_DEPTH = 0x00080008 on kPortRaw,
  // and custom HDR10 colorInfo propagates onto HFI_PROP_SIGNAL_COLOR_INFO (0x03000155).
  {
    EncMockOwner owner8;
    enc::Config cfg8;
    cfg8.codec = enc::Codec::Avc;
    cfg8.width = 1280u; cfg8.height = 720u;
    cfg8.bitrate = 4000000u; cfg8.fps = 30u; cfg8.gop = 30u;
    CHECK(enc::initEncLayout(owner8.layout, cfg8));
    owner8.allocArena();
    enc::Session<EncMockOwner> s8(owner8, owner8.layout);
    CHECK(s8.openAndStart(0x564500b5u, cfg8) == 0);
    auto *pDepth8 = owner8.findProp(enc::kPropLumaChromaBitDepth, enc::kPortRaw);
    CHECK(pDepth8 && pDepth8->data[0] == enc::kBitDepth8 && enc::kBitDepth8 == 0x00080008u);
    CHECK(s8.shutdown() == 0);

    EncMockOwner ownerHdr;
    enc::Config cfgHdr;
    cfgHdr.codec = enc::Codec::Hevc;
    cfgHdr.width = 1920u; cfgHdr.height = 1080u;
    cfgHdr.bitrate = 20000000u; cfgHdr.fps = 30u; cfgHdr.gop = 30u;
    cfgHdr.tenBit = true;
    // HDR10 PQ BT.2020 limited range: prim=9, xfer=16, matrix=9, described=1, full=0 -> 0x01091009
    cfgHdr.colorInfo = 0x01091009u;
    CHECK(enc::initEncLayout(ownerHdr.layout, cfgHdr));
    ownerHdr.allocArena();
    enc::Session<EncMockOwner> sHdr(ownerHdr, ownerHdr.layout);
    CHECK(sHdr.openAndStart(0x564500b6u, cfgHdr) == 0);
    auto *pClr = ownerHdr.findProp(enc::kPropSignalColorInfo, enc::kPortRaw);
    auto *pDepth10 = ownerHdr.findProp(enc::kPropLumaChromaBitDepth, enc::kPortRaw);
    CHECK(pClr && pClr->data[0] == 0x01091009u);
    CHECK(pDepth10 && pDepth10->data[0] == enc::kBitDepth10);
    CHECK(sHdr.shutdown() == 0);
  }

  // 4. convertAnnexB(..., tenBit=true) emits 10-bit Main10 hvcC record.
  {
    const uint8_t annexB[] = {
        0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x02,
        0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x72,
        0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x08
    };
    uint8_t hvcc[256] = {}, cfg[256] = {};
    uint32_t hvccLen = 0, cfgLen = 0;
    bool isKey = false;
    CHECK(enc::convertAnnexB(enc::Codec::Hevc, annexB, sizeof annexB,
                             hvcc, sizeof hvcc, hvccLen, cfg, sizeof cfg, cfgLen, isKey, true));
    CHECK(cfg[1] == 0x02u && cfg[16] == 0xfdu && cfg[17] == 0xfau && cfg[18] == 0xfau);
    // 8-bit HEVC Main hvcC MUST also emit chroma_format_idc = 1 (4:2:0 -> 0xfd), NEVER 0xfc (monochrome)!
    uint8_t cfg8[256] = {};
    uint32_t cfg8Len = 0;
    CHECK(enc::convertAnnexB(enc::Codec::Hevc, annexB, sizeof annexB,
                             hvcc, sizeof hvcc, hvccLen, cfg8, sizeof cfg8, cfg8Len, isKey, false));
    CHECK(cfg8[1] == 0x01u && cfg8[16] == 0xfdu && cfg8[17] == 0xf8u && cfg8[18] == 0xf8u);
  }

  // 5. Epba 10-bit attributes + ProfileLevel (13 H.265 Table A.8 levels, -12902 reject) + no "String" PropertyType.
  {
    const char *const kAllLevels[] = {
        "1_0", "2_0", "2_1", "3_0", "3_1", "4_0", "4_1", "5_0", "5_1", "5_2", "6_0", "6_1", "6_2",
        "AutoLevel",
    };
    for (const char *lvl : kAllLevels) {
      char s8[48] = {}, s10[48] = {};
      snprintf(s8, sizeof s8, "HEVC_Main_%s", lvl);
      snprintf(s10, sizeof s10, "HEVC_Main10_%s", lvl);
      CHECK(vte::isHevcMain8ProfileLevel(s8));
      CHECK(!vte::isHevcMain10ProfileLevel(s8));
      CHECK(vte::isHevcMain10ProfileLevel(s10));
      CHECK(!vte::isHevcMain8ProfileLevel(s10));

      bool tenBit = false;
      CHECK(vte::applyEncProfileLevel(3u, true, false, tenBit, s10) == 0 && tenBit);
      CHECK(vte::applyEncProfileLevel(3u, true, false, tenBit, s8) == 0 && !tenBit);
    }

    const char *const kInvalidLevels[] = {
        "HEVC_Main_7_0", "HEVC_Main10_7_0", "HEVC_Main_1_1", "HEVC_Main10_4_2",
        "HEVC_Main10", "HEVC_Main_", "HEVC_Main_3_0_extra", "HEVC_Main10_6_2x",
        "HEVC_Main12_AutoLevel", "HEVC_Main444_AutoLevel", "", "Bogus",
    };
    for (const char *bad : kInvalidLevels) {
      CHECK(!vte::isHevcMain8ProfileLevel(bad));
      CHECK(!vte::isHevcMain10ProfileLevel(bad));
      bool tenBit = false;
      CHECK(vte::applyEncProfileLevel(3u, true, false, tenBit, bad) == -12902 && !tenBit);
      tenBit = true;
      CHECK(vte::applyEncProfileLevel(3u, true, false, tenBit, bad) == -12902 && tenBit);
    }
    {
      bool tenBit = false;
      CHECK(vte::applyEncProfileLevel(3u, true, false, tenBit, nullptr) == -12902);
      CHECK(vte::applyEncProfileLevel(3u, true, false, tenBit, "H264_High_AutoLevel") == -12902);
      CHECK(vte::applyEncProfileLevel(1u, true, false, tenBit, "H264_High_AutoLevel") == 0);
      CHECK(vte::applyEncProfileLevel(1u, true, false, tenBit, "HEVC_Main10_5_1") == -12910);
      CHECK(vte::applyEncProfileLevel(3u, false, false, tenBit, "HEVC_Main10_5_1") == -12910);
      CHECK(vte::applyEncProfileLevel(3u, true, true, tenBit, "HEVC_Main10_5_1") == -12903);
      tenBit = true;
      CHECK(vte::applyEncProfileLevel(3u, true, true, tenBit, "HEVC_Main_5_1") == -12903);
    }

    // Supported encoder properties must not emit invalid PropertyType "String".
    {
      vtwire::Plist sp;
      const int spTop = vte::buildEncSupportedProperties(sp);
      uint8_t spBuf[768] = {};
      const uint32_t spLen = sp.write(spTop, spBuf, sizeof spBuf);
      CHECK(spLen > 40u);
      vte::BplistReader sbr;
      CHECK(sbr.parse(spBuf, spLen));
      bool sawProfileLevel = false, profileHasRW = false, profileHasPT = false, sawStringPT = false;
      sbr.forEachDict(sbr.topObject, [&](const char *propKey, uint64_t propValRef) {
        char pt[32] = {}, rw[32] = {};
        bool hasPT = false, hasRW = false;
        sbr.forEachDict(propValRef, [&](const char *ak, uint64_t avRef) {
          if (!strcmp(ak, "PropertyType") && sbr.asString(avRef, pt, sizeof pt)) hasPT = true;
          if (!strcmp(ak, "ReadWriteStatus") && sbr.asString(avRef, rw, sizeof rw)) hasRW = true;
          return true;
        });
        if (hasPT && !strcmp(pt, "String")) sawStringPT = true;
        if (!strcmp(propKey, "ProfileLevel")) {
          sawProfileLevel = true;
          profileHasPT = hasPT;
          profileHasRW = (hasRW && !strcmp(rw, "ReadWrite"));
        }
        return true;
      });
      CHECK(sawProfileLevel && profileHasRW && !profileHasPT && !sawStringPT);
    }

    vtwire::Plist p;
    const int top = vte::buildEpbaAttributes(p, 3840, 2160, true);
    uint8_t bp[512] = {};
    const uint32_t bn = p.write(top, bp, sizeof bp);
    CHECK(bn > 40u);
    vte::BplistReader br;
    CHECK(br.parse(bp, bn));
    bool sawAlign256 = false;
    br.forEachDict(br.topObject, [&](const char *k, uint64_t vRef) {
      int64_t iv = 0;
      if (!strcmp(k, "BytesPerRowAlignment") && br.asNumber(vRef, iv)) sawAlign256 = (iv == 256);
      return true;
    });
    CHECK(sawAlign256);
  }
}

static void testEncHfiGen2Contract()
{
  testAutoLevels();
  // Full 6-case matrix: 720p/1080p/4K x AVC/HEVC, plus 2048x1088 HEVC.
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Avc, 1280, 720);
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Hevc, 1280, 720);
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Avc, 1920, 1080);
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Hevc, 1920, 1080);
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Hevc, 2048, 1088);
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Avc, 3840, 2160);
  testEncHfiGen2ContractForCodec(pianovideo::encode::Codec::Hevc, 3840, 2160);
  testHevc10BitAndAdaptivePipe();
  testEncDiagOverrides();
  testEncHfiGen2ErrorAndDiag();
}

static void testReclaimJobOnConvertAnnexBFailure()
{
  struct MockJob {
    uint64_t token = 0;
    int64_t ptsVal = 0;
    bool active = false, submitted = false;
  };
  MockJob jobs[4] = {};
  jobs[0] = {101ull, 1000, true, true};
  jobs[1] = {102ull, 2000, true, false}; // queued, not yet submitted
  jobs[2] = {103ull, 3000, true, true};

  const uint8_t garbage[] = {0xde, 0xad, 0xbe, 0xef};
  uint8_t avcc[64] = {}, cfg[64] = {};
  uint32_t avccLen = 0, cfgLen = 0;
  bool isKey = false;
  const bool convOk = pianovideo::encode::convertAnnexB(
      pianovideo::encode::Codec::Avc, garbage, sizeof garbage, avcc, sizeof avcc, avccLen,
      cfg, sizeof cfg, cfgLen, isKey, false);
  CHECK(!convOk);
  if (!convOk) {
    CHECK(pianovideo::encode::reclaimSubmittedJob(jobs, 4u, 101ull));
  }
  CHECK(!jobs[0].active && !jobs[0].submitted && jobs[0].token == 0ull);
  CHECK(jobs[1].active && !jobs[1].submitted && jobs[1].token == 102ull);
  CHECK(jobs[2].active && jobs[2].submitted && jobs[2].token == 103ull);
  // Repeating or trying to reclaim an unsubmitted job must return false.
  CHECK(!pianovideo::encode::reclaimSubmittedJob(jobs, 4u, 101ull));
  CHECK(!pianovideo::encode::reclaimSubmittedJob(jobs, 4u, 102ull));
}

static void testCmdBuffersBoundsAndWraparound()
{
  namespace enc = pianovideo::encode;
  namespace ses = pianovideo::session;

  // Verify openAndStart() uses LCU-aligned cw/ch for stride/scanline (1920x1080 HEVC -> ch=1088).
  {
    enc::Config cfg{};
    cfg.codec = enc::Codec::Hevc;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.fps = 30u;
    cfg.bitrate = 4000000u;
    EncMockOwner owner;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    owner.allocArena();
    enc::Session<EncMockOwner> s(owner, owner.layout);
    CHECK(s.openAndStart(0x56450077u, cfg) == 0);
    auto *pStride = owner.findProp(enc::kPropLinearStrideScanline, enc::kPortRaw);
    const uint32_t cw = ses::alignUp(cfg.width, 32u), ch = ses::alignUp(cfg.height, 32u);
    CHECK(pStride && pStride->data.size() == 2u);
    CHECK(pStride->data[0] == ((ses::nv12Stride(cw) << 16) | ses::nv12Scanlines(ch)));
    CHECK(pStride->data[1] == ((ses::nv12Stride(cw) << 16) | ses::nv12UvScanlines(ch)));
    CHECK(s.shutdown() == 0);
  }

  auto makeSession = [](EncMockOwner &owner, enc::Session<EncMockOwner> &s, enc::Config &cfg) {
    cfg.codec = enc::Codec::Avc;
    cfg.width = 320u;
    cfg.height = 240u;
    cfg.fps = 30u;
    cfg.bitrate = 1000000u;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    owner.allocArena();
    CHECK(s.openAndStart(0x56450088u, cfg) == 0);
  };

  // 1. Mismatched IOVA (v[2] != buf->iova()) rejected fail-closed without clearing bsQueued or emitting output.
  {
    EncMockOwner owner; enc::Config cfg{};
    enc::Session<EncMockOwner> s(owner, owner.layout);
    makeSession(owner, s, cfg);
    auto *bs0 = owner.layout.find(ses::Bitstream, 0u);
    CHECK(bs0 && s.bsQueued[0]);
    owner.postBufReply(0x56450088u, enc::kPortBitstream, ses::Bitstream, 0u, bs0->capacity, 64u, 1ull, 0u, 1u, 0u, true, bs0->iova() + 0x1000u);
    CHECK(s.pump() == pianovideo::kErrHfi && s.bsQueued[0] && s.encoded == 0u && s.outCount == 0u);
  }

  // 2. v[6] (dataOffset) > buf->capacity rejected fail-closed.
  {
    EncMockOwner owner; enc::Config cfg{};
    enc::Session<EncMockOwner> s(owner, owner.layout);
    makeSession(owner, s, cfg);
    auto *bs0 = owner.layout.find(ses::Bitstream, 0u);
    owner.postBufReply(0x56450088u, enc::kPortBitstream, ses::Bitstream, 0u, bs0->capacity, 1u, 2ull, 0u, 1u, bs0->capacity + 1u);
    CHECK(s.pump() == pianovideo::kErrHfi && s.bsQueued[0] && s.encoded == 0u);
  }

  // 3. v[7] (dataSize) > buf->capacity - v[6] (including uint32 wraparound) rejected fail-closed.
  {
    EncMockOwner owner; enc::Config cfg{};
    enc::Session<EncMockOwner> s(owner, owner.layout);
    makeSession(owner, s, cfg);
    auto *bs0 = owner.layout.find(ses::Bitstream, 0u);
    owner.postBufReply(0x56450088u, enc::kPortBitstream, ses::Bitstream, 0u, bs0->capacity, 0xffffffffu, 3ull, 0u, 1u, 16u);
    CHECK(s.pump() == pianovideo::kErrHfi && s.bsQueued[0] && s.encoded == 0u);
    s.error = 0;
    owner.postBufReply(0x56450088u, enc::kPortBitstream, ses::Bitstream, 0u, bs0->capacity, bs0->capacity, 4ull, 0u, 1u, 1u);
    CHECK(s.pump() == pianovideo::kErrHfi && s.bsQueued[0] && s.encoded == 0u);
  }

  // 4. Packet size wraparound in receive() (at + p[0] would wrap uint32).
  {
    EncMockOwner owner; enc::Config cfg{};
    enc::Session<EncMockOwner> s(owner, owner.layout);
    makeSession(owner, s, cfg);
    uint32_t msg[16] = {};
    msg[0] = 64u;
    msg[1] = 0x56450088u;
    msg[7] = 1u;
    msg[8] = 0xfffffff0u; // >= 32, aligned to 4, wraps at + p[0]
    CHECK(s.receive(msg, 64u) == pianovideo::kErrHfi);
  }

  // 5. Null o.dma.arena rejected cleanly in submit() and receive().
  {
    EncMockOwner owner; enc::Config cfg{};
    enc::Session<EncMockOwner> s(owner, owner.layout);
    makeSession(owner, s, cfg);
    owner.dma.arena = nullptr;
    std::vector<uint8_t> y(320u * 240u, 0x10u), uv(320u * 120u, 0x80u);
    CHECK(s.submit(y.data(), 320u, uv.data(), 320u, 320u, 240u, 5ull, false) == pianovideo::kErrHfi);
    s.error = 0;
    auto *bs0 = owner.layout.find(ses::Bitstream, 0u);
    owner.postBufReply(0x56450088u, enc::kPortBitstream, ses::Bitstream, 0u, bs0->capacity, 64u, 6ull, 0u, 1u);
    CHECK(s.pump() == pianovideo::kErrHfi && s.encoded == 0u);
  }

  // 6. Valid non-zero v[6] (dataOffset) is propagated in Output::dataOffset.
  {
    EncMockOwner owner; enc::Config cfg{};
    enc::Session<EncMockOwner> s(owner, owner.layout);
    makeSession(owner, s, cfg);
    auto *bs0 = owner.layout.find(ses::Bitstream, 0u);
    owner.postBufReply(0x56450088u, enc::kPortBitstream, ses::Bitstream, 0u, bs0->capacity, 64u, 7ull, 0u, 1u, 32u);
    enc::Session<EncMockOwner>::Output out{};
    CHECK(s.pump() == 0 && s.popOutput(out) && out.bytes == 64u && out.dataOffset == 32u && out.token == 7ull);
  }
}

static void testParseForceKeyFrame()
{
  using namespace vtwire;
  namespace vtenc = pianovideo::vtenc;
  namespace enc = pianovideo::encode;
  const uint8_t uuid[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
  auto buildEfrm = [&](const char *key, bool useBool, bool boolVal, bool addFpr, bool addOther = false) {
    std::vector<uint8_t> out(512);
    Writer w(out.data(), uint32_t(out.size()));
    w.header(cc("efrm"), FlagRequest, uuid, 7u);
    w.s64(cc(",frm"), 42);
    if (addFpr) {
      Plist p;
      int ks[2] = {}, vs[2] = {};
      unsigned count = 0;
      if (addOther) {
        ks[count] = p.string("OtherOption");
        vs[count] = p.integer(9);
        ++count;
      }
      ks[count] = p.string(key);
      vs[count] = useBool ? p.boolean(boolVal) : p.integer(1);
      ++count;
      w.plist(cc(",fpr"), p, p.dict(ks, vs, count));
    }
    CHECK(w.ok());
    out.resize(w.size());
    return out;
  };
  const auto missing = buildEfrm("EncoderForceKeyframe", true, true, false);
  const auto oldName = buildEfrm("ForceKeyFrame", true, true, true);
  const auto yes = buildEfrm("EncoderForceKeyframe", true, true, true);
  const auto no = buildEfrm("EncoderForceKeyframe", true, false, true);
  const auto nonBool = buildEfrm("EncoderForceKeyframe", false, true, true);
  const auto mixed = buildEfrm("EncoderForceKeyframe", true, true, true, true);
  CHECK(!vtenc::parseForceKeyFrame(missing.data(), uint32_t(missing.size())));
  CHECK(!vtenc::parseForceKeyFrame(oldName.data(), uint32_t(oldName.size())));
  CHECK(vtenc::parseForceKeyFrame(yes.data(), uint32_t(yes.size())));
  CHECK(!vtenc::parseForceKeyFrame(no.data(), uint32_t(no.size())));
  CHECK(!vtenc::parseForceKeyFrame(nonBool.data(), uint32_t(nonBool.size())));
  CHECK(vtenc::parseForceKeyFrame(mixed.data(), uint32_t(mixed.size())));

  // Malformed ,fpr payload must return false without crashing.
  std::vector<uint8_t> bad(128);
  Writer bw(bad.data(), uint32_t(bad.size()));
  bw.header(cc("efrm"), FlagRequest, uuid, 8u);
  const uint8_t junk[12] = {'b','p','l','i','s','t','0','0',1,2,3,4};
  bw.rawParam(cc(",fpr"), cc("=pls"), junk, sizeof junk);
  CHECK(bw.ok() && !vtenc::parseForceKeyFrame(bad.data(), bw.size()));

  // Verify parsed forceKey drives kPropRequestSyncFrame on kPortRaw (and not when false).
  EncMockOwner owner;
  enc::Config cfg{};
  cfg.codec = enc::Codec::Avc;
  cfg.width = 320u;
  cfg.height = 240u;
  cfg.fps = 30u;
  cfg.bitrate = 1000000u;
  CHECK(enc::initEncLayout(owner.layout, cfg));
  owner.allocArena();
  enc::Session<EncMockOwner> s(owner, owner.layout);
  CHECK(s.openAndStart(0x564500aau, cfg) == 0);
  std::vector<uint8_t> y(320u * 240u, 0x20u), uv(320u * 120u, 0x80u);
  owner.sent.clear();
  CHECK(s.submit(y.data(), 320u, uv.data(), 320u, 320u, 240u, 1ull,
                 vtenc::parseForceKeyFrame(no.data(), uint32_t(no.size()))) == 0);
  CHECK(!owner.findProp(enc::kPropRequestSyncFrame, enc::kPortRaw));
  owner.sent.clear();
  CHECK(s.submit(y.data(), 320u, uv.data(), 320u, 320u, 240u, 2ull,
                 vtenc::parseForceKeyFrame(yes.data(), uint32_t(yes.size()))) == 0);
  auto *pKey = owner.findProp(enc::kPropRequestSyncFrame, enc::kPortRaw);
  CHECK(pKey && pKey->data.size() == 1u && pKey->data[0] == enc::kSyncFrameWithPrefixSeqHdr);
  CHECK(s.shutdown() == 0);
}

static void testEncFaultIsolation()
{
  namespace enc = pianovideo::encode;
  // 1. Session-scoped error stays recoverable and allows clean STOP/CLOSE shutdown(true).
  {
    EncMockOwner owner;
    enc::Config cfg{};
    cfg.codec = enc::Codec::Avc;
    cfg.width = 320u;
    cfg.height = 240u;
    cfg.fps = 30u;
    cfg.bitrate = 1000000u;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    owner.allocArena();
    enc::Session<EncMockOwner> s(owner, owner.layout);
    CHECK(s.openAndStart(0x564500bbu, cfg) == 0);
    owner.postMsg(0x564500bbu, 0x04000001u, pianovideo::kHfiFwSessionError, enc::kPortRaw);
    CHECK(s.pump() == pianovideo::kErrHfi);
    CHECK(!s.coreFatal && s.sessionRecoverable());
    owner.stopPorts.clear();
    CHECK(s.shutdown(true) == 0 && s.closed);
    CHECK(owner.stopPorts.size() == 2u && owner.stopPorts[0] == enc::kPortRaw && owner.stopPorts[1] == enc::kPortBitstream);
  }
  // 2. System error marks coreFatal=true and refuses recovery shutdown(true).
  {
    EncMockOwner owner;
    enc::Config cfg{};
    cfg.codec = enc::Codec::Avc;
    cfg.width = 320u;
    cfg.height = 240u;
    cfg.fps = 30u;
    cfg.bitrate = 1000000u;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    owner.allocArena();
    enc::Session<EncMockOwner> s(owner, owner.layout);
    CHECK(s.openAndStart(0x564500ccu, cfg) == 0);
    owner.postMsg(0x564500ccu, 0x05000001u, pianovideo::kHfiFwSystemError, enc::kPortNone);
    CHECK(s.pump() == pianovideo::kErrHfi);
    CHECK(s.coreFatal && !s.sessionRecoverable());
    CHECK(s.shutdown(true) == pianovideo::kErrHfi);
  }
}

static void testLowLatencyRateControl()
{
  namespace enc = pianovideo::encode;
  namespace vte = pianovideo::vtenc;
  // 1. Supported properties advertise EnableLowLatencyRateControl.
  {
    vtwire::Plist p;
    const int top = vte::buildEncSupportedProperties(p);
    uint8_t bp[1024] = {};
    const uint32_t bn = p.write(top, bp, sizeof bp);
    CHECK(bn > 40u);
    const std::string text(reinterpret_cast<const char *>(bp), bn);
    CHECK(text.find("EnableLowLatencyRateControl") != std::string::npos);
  }
  // 2. lowLatencyRc=true configures kRateControlOff(3), kPropQpPacked, kPropLtrCount, kPropLayerEncodingType/Count,
  //    and per-frame FrameOpts emits kPropLtrMark and kPropLtrUse on kPortRaw.
  {
    EncMockOwner owner;
    enc::Config cfg{};
    cfg.codec = enc::Codec::Avc;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.fps = 60u;
    cfg.bitrate = 4000000u;
    cfg.lowLatencyRc = true;
    cfg.ltrCount = 2u;
    cfg.layers = 2u;
    CHECK(enc::initEncLayout(owner.layout, cfg));
    owner.allocArena();
    enc::Session<EncMockOwner> s(owner, owner.layout);
    CHECK(s.openAndStart(0x564500ddu, cfg) == 0);
    auto *pRc = owner.findProp(enc::kPropRateControl, enc::kPortBitstream);
    auto *pQp = owner.findProp(enc::kPropQpPacked, enc::kPortBitstream);
    auto *pLtr = owner.findProp(enc::kPropLtrCount, enc::kPortBitstream);
    auto *pLType = owner.findProp(enc::kPropLayerEncodingType, enc::kPortBitstream);
    auto *pLCnt = owner.findProp(enc::kPropLayerCount, enc::kPortBitstream);
    CHECK(pRc && pRc->data.size() == 1u && pRc->data[0] == enc::kRateControlOff);
    CHECK(pQp && pQp->data.size() == 1u && pQp->data[0] == enc::packedQp(enc::kDefaultQp));
    CHECK(pLtr && pLtr->data.size() == 1u && pLtr->data[0] == 2u);
    CHECK(pLType && pLType->data.size() == 1u && pLType->data[0] == enc::kHierPSlidingWindow);
    CHECK(pLCnt && pLCnt->data.size() == 1u && pLCnt->data[0] == 2u);

    std::vector<uint8_t> y(1280u * 720u, 0x20u), uv(1280u * 360u, 0x80u);
    owner.sent.clear();
    enc::Session<EncMockOwner>::FrameOpts fo{};
    fo.qp = 24u;
    fo.markLtr = 1;
    fo.useLtr = 1u;
    CHECK(s.submit(y.data(), 1280u, uv.data(), 1280u, 1280u, 720u, 1ull, false, &fo) == 0);
    auto *pFrameQp = owner.findProp(enc::kPropQpPacked, enc::kPortRaw);
    auto *pMark = owner.findProp(enc::kPropLtrMark, enc::kPortRaw);
    auto *pUse = owner.findProp(enc::kPropLtrUse, enc::kPortRaw);
    CHECK(pFrameQp && pFrameQp->data.size() == 1u && pFrameQp->data[0] == enc::packedQp(24u));
    CHECK(pMark && pMark->data.size() == 1u && pMark->data[0] == 1u);
    CHECK(pUse && pUse->data.size() == 1u && pUse->data[0] == 1u);
    CHECK(s.shutdown() == 0);
  }
}

static void testAsynchronousFinishOrdering()
{
  using pianovideo::admission::FinalPicture;
  using pianovideo::admission::CallbackWait;
  namespace stream = pianovideo::stream;
  const auto type = vtwire::cc("Demt");
  stream::InvalidateGate debt;
  stream::Guest guest;
  debt.workerRunning = true;
  CHECK(guest.begin(101, type, 100) && debt.onRequestSent(101, type));
  FinalPicture ready{1, debt.unanswered, true, false, true, false, false};
  bool wanted = true;
  uint64_t deadline = 3000;
  CHECK(ready.takeFinish(wanted, deadline, 111, 100) == 111);
  CHECK(!wanted && !deadline && !ready.takeFinish(wanted, deadline, 111, 101));
  // The early dfin returns no picture credit and pays no invalidate debt.
  CHECK(guest.matches(101, type) && !guest.expired(2099) && guest.expired(2100));
  debt.onInvalidate(115);
  debt.onWorkerExit();
  uint64_t reply = 0;
  CHECK(!debt.takeAnswer(reply));
  CHECK(!debt.onGuestReply(102, type));
  CHECK(debt.onGuestReply(101, type) && !debt.onGuestReply(101, type));
  CHECK(debt.takeAnswer(reply) && reply == 115 && !debt.takeAnswer(reply));
  for (unsigned n = 0; n < 7; ++n) {
    auto blocked = ready;
    if (n == 0) blocked.pending = 2;
    if (n == 1) blocked.owed = 2;
    if (n == 2) blocked.accepted = false;
    if (n == 3) blocked.synchronous = true;
    if (n == 4) blocked.hasImage = false;
    if (n == 5) blocked.otherWork = true;
    if (n == 6) blocked.failed = true;
    wanted = true;
    deadline = 3000;
    CHECK(!blocked.takeFinish(wanted, deadline, 111, 2000));
    CHECK(wanted && deadline == 3000);
  }
  CHECK(!ready.takeFinish(wanted, deadline, 111, 3000));
  CHECK(wanted && deadline == 3000);

  // Replay the measured 16025 ms callback. A reply is neither invented
  // nor accepted for a different request when the queue drains.
  stream::Guest terminal;
  CallbackWait wait;
  CHECK(terminal.begin(101, type, 100));
  wait.begin(101, 100, terminal.deadline);
  CHECK(!wait.observe(101, 120, terminal.deadline, true));
  CHECK(!wait.observe(101, 200, terminal.deadline, false));
  CHECK(!wait.observe(102, 300, terminal.deadline, true));
  auto undrained = wait;
  CHECK(undrained.expired(terminal, 2100));
  CHECK(!undrained.observe(101, 2100, terminal.deadline, true));
  CHECK(!undrained.parked(101));
  CHECK(wait.observe(101, 300, terminal.deadline, true));
  CHECK(wait.parked(101) && terminal.matches(101, type) && !terminal.replied);
  CHECK(!wait.expired(terminal, 16125));
  CHECK(!terminal.reply(100, type));
  const auto abandoned = wait;
  CHECK(abandoned.expired(terminal, 30300));
  auto resumed = wait;
  auto blocking = terminal;
  resumed.demand(101, 4000, blocking.deadline);
  CHECK(!resumed.parked(101) && blocking.deadline == 6000);
  resumed.demand(101, 5000, blocking.deadline);
  CHECK(!resumed.expired(blocking, 5999) && resumed.expired(blocking, 6000));
  auto nearLimit = wait;
  auto finalWait = terminal;
  nearLimit.demand(101, 30200, finalWait.deadline);
  CHECK(finalWait.deadline == 30300 && nearLimit.expired(finalWait, 30300));
  CHECK(wait.budget == 2000 && terminal.deadline == 2100);
  CHECK(terminal.reply(101, type) && !terminal.reply(101, type));
  CHECK(!wait.expired(terminal, 30300));
  CHECK(terminal.begin(102, type, 31000));
  CHECK(!wait.parked(102) && wait.expired(terminal, 33000));
}

static void testAdmissionAndPixelFormats()
{
  namespace gate = pianovideo::admission;
  namespace vte = pianovideo::vtenc;
  using namespace vtwire;
  struct Job {
    bool active = false;
    uint64_t serial = 0;
    gate::Ticket reply;
  } jobs[32]{};
  // Fill every entry before servicing a completion. An unpublished
  // request cannot reach hardware or overtake an older admission.
  unsigned acknowledged = 0;
  for (unsigned id=1; id<=32; ++id) {
    const auto q=gate::inspect(jobs);
    CHECK(q.free>=0 && q.accepted<=gate::kWindow);
    auto &next = jobs[q.free];
    next = Job{true,id,{id,300,!q.immediate()}};
    if (q.immediate()) ++acknowledged;
  }
  CHECK(acknowledged==gate::kWindow && gate::inspect(jobs).free<0);
  CHECK(!gate::inspect(jobs).ready());
  for (unsigned n=1; n<=24; ++n) {
    jobs[n-1].active=false;
    const auto q=gate::inspect(jobs);
    CHECK(!q.immediate() && q.ready());
    auto &j=jobs[q.next];
    CHECK(j.serial==n+gate::kWindow && j.reply.request==acknowledged+1);
    CHECK(!gate::expired(j.reply,299));
    CHECK(!gate::expired(j.reply,3299));
    CHECK(gate::expired(j.reply,3300));
    ++acknowledged;
    j.reply={};
    CHECK(!gate::expired(j.reply,9900));
  }
  CHECK(acknowledged==32 && !gate::inspect(jobs).deferred);
  for (auto &job:jobs) job={};
  CHECK(gate::inspect(jobs).immediate());
  CHECK(gate::deferReuse(true,true,true,7,0,16,7));
  CHECK(!gate::deferReuse(true,true,true,8,0,16,7));
  CHECK(!gate::deferReuse(true,false,true,7,0,16,7));
  CHECK(!gate::deferReuse(true,true,true,7,-1,16,7));
  CHECK(!gate::deferReuse(true,true,true,7,16,16,7));
  CHECK(!gate::deferReuse(false,true,true,7,0,16,7));
  for (unsigned mode=0; mode<3; ++mode) {
    Plist p;
    const int top=vte::buildEpbaAttributes(p,3840,2160,mode==2,mode==1);
    uint8_t bytes[768]{};
    const auto len=p.write(top,bytes,sizeof bytes);
    vte::BplistReader reader;
    CHECK(reader.parse(bytes,len));
    bool saw=false,aligned=false;
    reader.forEachDict(reader.topObject,[&](const char *key,uint64_t ref) {
      if (!strcmp(key,"PixelFormatType")) {
        uint64_t off=0;
        CHECK(reader.objectOffset(ref,off));
        const unsigned count=mode==2?1:mode==1?3:2;
        CHECK(bytes[off]==(0xa0|count));
        const uint32_t formats[]={cc("420v"),cc("420f"),cc("x420")};
        for (unsigned i=0;i<count;++i) {
          uint64_t index=0;
          int64_t value=-1;
          CHECK(reader.readRef(off+1+i*reader.refSize,index) && reader.asNumber(index,value));
          CHECK(value==formats[mode==2?2:i]);
        }
        saw=true;
      } else if (!strcmp(key,"BytesPerRowAlignment")) {
        int64_t align=0;
        aligned=reader.asNumber(ref,align) && align==(mode?256:16);
      }
      return true;
    });
    CHECK(saw && aligned);
  }
}

int main()
{
  testAdmissionAndPixelFormats();
  testAsynchronousFinishOrdering();
  testLayout();
  testAvcAnnexBAndWire();
  testHevcAnnexBAndWire();
  test4KQueueSizingAndBufferReuse();
  testEncoderCacheMaintenanceGating();
  testVtInventoryAndEncWire();
  testEncHfiGen2Contract();
  testReclaimJobOnConvertAnnexBFailure();
  testCmdBuffersBoundsAndWraparound();
  testParseForceKeyFrame();
  testEncFaultIsolation();
  testLowLatencyRateControl();
  if (failures) {
    std::printf("PianoVideo encode host tests: %d failed\n", failures);
    return 1;
  }
  std::printf("PianoVideo encode host tests: all passed\n");
  return 0;
}
