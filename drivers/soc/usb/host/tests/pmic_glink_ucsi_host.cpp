// SPDX-License-Identifier: BSD-2-Clause-Patent
// Comprehensive offline host tests for vendored Qualcomm ADSP/GLINK C engines
// (QcomSmem, QcomSmp2p, QcomQmp, QcomRpmh, QcomMdt, FatVolume, QcomGlink) and PmicGlinkUcsi.
#include "PmicGlinkUcsi.h"
#include "../PianoUsbHost/DisplayPortWitness.h"
#include "FatVolume.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

using namespace muyuadsp;
using namespace pianoucsi;

static int failures = 0;
#define CHECK(c)                                                        \
  do {                                                                  \
    if (!(c)) {                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

namespace {

void wr16(uint8_t *p, uint16_t v)
{
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
}

void wr32(uint8_t *p, uint32_t v)
{
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
  p[2] = uint8_t(v >> 16);
  p[3] = uint8_t(v >> 24);
}

// ----------------------------------------------------------------------------- 1. SMEM + SMP2P
void testSmemAndSmp2p()
{
  constexpr uint32_t kSmemSize = 64u * 1024u;
  std::vector<uint8_t> mem(kSmemSize, 0);
  const uint32_t toc = kSmemSize - 0x1000u;
  wr32(&mem[toc + 0], 0x434f5424u);   // "$TOC"
  wr32(&mem[toc + 4], 1u);
  wr32(&mem[toc + 8], 1u);            // 1 partition entry
  const uint32_t e = toc + 32u;
  const uint32_t partOff = 0x1000u, partSize = 0x4000u;
  wr32(&mem[e + 0], partOff);
  wr32(&mem[e + 4], partSize);
  wr32(&mem[e + 12], (2u << 16) | 0u);  // host0=0 (APPS), host1=2 (ADSP)
  wr32(&mem[e + 16], 32u);

  wr32(&mem[partOff + 0], 0x54525024u);   // "$PRT"
  wr32(&mem[partOff + 4], (2u << 16) | 0u);
  wr32(&mem[partOff + 8], partSize);
  wr32(&mem[partOff + 12], 32u);
  wr32(&mem[partOff + 16], partSize);

  QcomSmem smem = {mem.data(), kSmemSize};
  QcomSmemPartition part = {};
  CHECK(qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, 2u, &part) == QcomSmemOk);
  CHECK(qcom_smem_alloc(&smem, &part, 429u, QCOM_SMP2P_ITEM_BYTES) == QcomSmemOk);
  CHECK(qcom_smem_alloc(&smem, &part, 429u, QCOM_SMP2P_ITEM_BYTES) == QcomSmemExists);
  uint32_t off429 = 0, sz429 = 0;
  CHECK(qcom_smem_find(&smem, &part, 429u, &off429, &sz429) == QcomSmemOk);
  CHECK(sz429 >= QCOM_SMP2P_ITEM_BYTES);

  CHECK(qcom_smem_alloc(&smem, &part, 443u, QCOM_SMP2P_ITEM_BYTES) == QcomSmemOk);
  uint32_t off443 = 0, sz443 = 0;
  CHECK(qcom_smem_find(&smem, &part, 443u, &off443, &sz443) == QcomSmemOk);

  QcomSmp2p apps = {}, adsp = {};
  auto *outWords = reinterpret_cast<volatile uint32_t *>(&mem[off429]);
  auto *inWords = reinterpret_cast<volatile uint32_t *>(&mem[off443]);
  qcom_smp2p_init_out(&apps, outWords, 0, 2);
  qcom_smp2p_init_out(&adsp, inWords, 2, 0);
  const int masterIdx = qcom_smp2p_add_entry(&apps, "master-kernel");
  const int slaveIdx = qcom_smp2p_add_entry(&adsp, "slave-kernel");
  CHECK(masterIdx == 0 && slaveIdx == 0);
  apps.in = inWords;

  CHECK(qcom_smp2p_update(&apps, masterIdx, 1u, 1u) == 1);
  CHECK(qcom_smp2p_out_value(&apps, masterIdx) == 1u);

  uint32_t val = 0, changed = 0;
  CHECK(qcom_smp2p_update(&adsp, slaveIdx, 0xffffffffu, 0x2u) == 1);   // READY bit 1
  (void)qcom_smp2p_service(&apps, "slave-kernel", &val, &changed);
  CHECK(val == 0x2u && (changed & 0x2u));

  CHECK(qcom_smp2p_update(&adsp, slaveIdx, 0xffffffffu, 0x6u) == 1);   // HANDOVER bit 2
  (void)qcom_smp2p_service(&apps, "slave-kernel", &val, &changed);
  CHECK(val == 0x6u && changed == 0x4u);
}

// ----------------------------------------------------------------------------- 2. QMP
void testQmp()
{
  std::vector<uint8_t> ram(0x400, 0);
  // Words (byte/4): 0=MAIL, 1=version, 3..6=ucore link/ch, 9..14=mcore link/ch/size/offset
  wr32(&ram[0x00], 0x4d41494cu);
  wr32(&ram[0x04], 1u);
  wr32(&ram[0x34], 0x80u);   // D_MCORE_SIZE (box size >= 0x68)
  wr32(&ram[0x38], 0x40u);   // D_MCORE_OFFSET (box offset >= 0x3c)

  auto *w = reinterpret_cast<volatile uint32_t *>(ram.data());
  int kicks = 0;
  QcomQmp q = {};
  qcom_qmp_init(&q, w, 0x400u, [](void *ctx) { ++*static_cast<int *>(ctx); }, &kicks);
  CHECK(qcom_qmp_step(&q) == QcomQmpLinkWait);
  CHECK(kicks == 1);
  // AOP mirrors link_up -> D_MCORE_LINK_ACK (0x28)
  wr32(&ram[0x28], 0x0000ffffu);
  CHECK(qcom_qmp_step(&q) == QcomQmpChannelWait);
  // AOP brings up its channel -> D_UCORE_CH (0x14)
  wr32(&ram[0x14], 0x0000ffffu);
  CHECK(qcom_qmp_step(&q) == QcomQmpAckWait);
  // AOP acks our channel -> D_MCORE_CH_ACK (0x30)
  wr32(&ram[0x30], 0x0000ffffu);
  CHECK(qcom_qmp_step(&q) == QcomQmpOpen);

  CHECK(qcom_qmp_send(&q, "{class: image, res: load_state, name: adsp, val: on}") == QcomQmpSending);
  CHECK(std::strcmp(reinterpret_cast<const char *>(&ram[0x44]), "{class: image, res: load_state, name: adsp, val: on}") == 0);
  wr32(&ram[0x40], 0u);
  CHECK(qcom_qmp_step(&q) == QcomQmpOpen);
}

// ----------------------------------------------------------------------------- 3. RPMh cmd-db + RSC
void testRpmh()
{
  std::vector<uint8_t> db(512, 0);
  wr32(&db[0], 1u);
  wr32(&db[4], QCOM_CMD_DB_MAGIC);
  // Slave 0 at bytes 8..23: id=1, heads=0, data=48, count=2
  wr16(&db[8 + 0], 1u);
  wr16(&db[8 + 2], 0u);
  wr16(&db[8 + 4], 48u);
  wr16(&db[8 + 6], 2u);
  // Entry 0: lcx.lvl (addr 0x10000, aux 6 bytes at data+0 -> levels [48, 128, 256])
  std::memcpy(&db[144 + 0], "lcx.lvl\0", 8);
  wr32(&db[144 + 16], 0x10000u);
  wr16(&db[144 + 20], 6u);
  wr16(&db[144 + 22], 0u);
  wr16(&db[144 + 48 + 0], 48u);
  wr16(&db[144 + 48 + 2], 128u);
  wr16(&db[144 + 48 + 4], 256u);
  // Entry 1: lmx.lvl (addr 0x10040, aux 4 bytes at data+8 -> levels [64, 320])
  std::memcpy(&db[144 + 24], "lmx.lvl\0", 8);
  wr32(&db[144 + 24 + 16], 0x10040u);
  wr16(&db[144 + 24 + 20], 4u);
  wr16(&db[144 + 24 + 22], 8u);
  wr16(&db[144 + 48 + 8], 64u);
  wr16(&db[144 + 48 + 10], 320u);

  QcomRpmhResource lcx = {}, lmx = {};
  CHECK(qcom_cmd_db_find(db.data(), db.size(), "lcx.lvl", &lcx) == QcomRpmhOk);
  CHECK(qcom_cmd_db_find(db.data(), db.size(), "lmx.lvl", &lmx) == QcomRpmhOk);
  CHECK(lcx.address == 0x10000u && lcx.level_count == 3u);
  CHECK(lmx.address == 0x10040u && lmx.level_count == 2u);

  uint32_t idx = 0;
  CHECK(qcom_rpmh_level_index(&lcx, 0xffffffffu, &idx) == QcomRpmhOk && idx == 2u);
  CHECK(qcom_rpmh_level_index(&lmx, 0u, &idx) == QcomRpmhOk && idx == 0u);
  const QcomRscLayout layout = qcom_rsc_layout(0x00030000u);
  CHECK(layout.cmd_stride == 24u);
}

// ----------------------------------------------------------------------------- 4. MDT + FAT32
void testMdtAndFat()
{
  // Synthetic ELF32 split image (3 headers: ELF+PHDR, HASH, LOAD)
  std::vector<uint8_t> img(8192, 0);
  // ELF32 header (52 B): e_ident, e_type, e_machine, e_version, e_entry, e_phoff=52, ..., e_ehsize=52, e_phentsize=32, e_phnum=3
  img[0] = 0x7f; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
  img[4] = 1; img[5] = 1; img[6] = 1;
  wr16(&img[16], 2u);
  wr32(&img[28], 52u);
  wr16(&img[40], 52u);
  wr16(&img[42], 32u);
  wr16(&img[44], 3u);
  const uint32_t hdrBytes = 52u + 3u * 32u;
  // PHDR 0: headers (type=1 PT_LOAD or 0, off=0, filesz=hdrBytes)
  wr32(&img[52 + 0 * 32 + 0], 0u);
  wr32(&img[52 + 0 * 32 + 4], 0u);
  wr32(&img[52 + 0 * 32 + 16], hdrBytes);
  // PHDR 1: HASH segment (flags=QCOM_MDT_TYPE_HASH, off=4096, filesz=256)
  wr32(&img[52 + 1 * 32 + 0], 0u);
  wr32(&img[52 + 1 * 32 + 4], 4096u);
  wr32(&img[52 + 1 * 32 + 16], 256u);
  wr32(&img[52 + 1 * 32 + 24], QCOM_MDT_TYPE_HASH);
  // PHDR 2: LOAD segment relocatable (type=1 PT_LOAD, off=4352, paddr=0x10000, filesz=64, memsz=4096, flags=PF_R|RELOC)
  wr32(&img[52 + 2 * 32 + 0], 1u);
  wr32(&img[52 + 2 * 32 + 4], 4352u);
  wr32(&img[52 + 2 * 32 + 12], 0x10000u);
  wr32(&img[52 + 2 * 32 + 16], 64u);
  wr32(&img[52 + 2 * 32 + 20], 4096u);
  wr32(&img[52 + 2 * 32 + 24], QCOM_MDT_RELOCATABLE | 4u);
  img[4096] = 0x5au;
  img[4352] = 0x7bu;

  auto memRead = [](void *ctx, uint64_t off, void *to, size_t len) -> int {
    const auto &v = *static_cast<const std::vector<uint8_t> *>(ctx);
    if (off + len > v.size()) return -1;
    std::memcpy(to, v.data() + off, len);
    return 0;
  };
  QcomMdtImage mdt = {};
  CHECK(qcom_mdt_parse(&mdt, img.size(), memRead, &img) == QcomMdtOk);
  CHECK(mdt.relocatable == 1u);
  CHECK(qcom_mdt_metadata_size(&mdt) == hdrBytes + 256u);
  std::vector<uint8_t> meta(qcom_mdt_metadata_size(&mdt), 0);
  CHECK(qcom_mdt_metadata(&mdt, memRead, &img, meta.data(), meta.size()) == QcomMdtOk);
  CHECK(meta[hdrBytes] == 0x5au);
  CHECK(qcom_mdt_span(&mdt) == 4096u);
  uint64_t segAt = 999u;
  CHECK(qcom_mdt_place(&mdt, 2u, 0xa1900000ULL, 0x80000u, &segAt) == QcomMdtOk && segAt == 0u);

  QcomMdtSplit split = {};
  std::vector<uint8_t> b00(4096, 0);
  std::memcpy(b00.data(), img.data(), hdrBytes);
  CHECK(qcom_mdt_split(&split, b00.data(), hdrBytes) == 0);
  CHECK(split.count == 3u && split.piece[2].size == 64u);

  // Minimal in-memory FAT16 volume (>= 4085 clusters) with "IMAGE/ADSP.MDT"
  constexpr uint32_t kSec = 512u, kRes = 2u, kFatSec = 17u, kRootEnt = 16u, kSpc = 1u;
  constexpr uint32_t kRootSec = (kRootEnt * 32u + kSec - 1u) / kSec;   // 1
  constexpr uint32_t kDataSec = kRes + kFatSec + kRootSec;              // 20
  constexpr uint32_t kTotalSec = kDataSec + 4100u;                      // 4100 clusters (FAT16)
  std::vector<uint8_t> disk(kTotalSec * kSec, 0);
  wr16(&disk[11], kSec);
  disk[13] = kSpc;
  wr16(&disk[14], kRes);
  disk[16] = 1u;
  wr16(&disk[17], kRootEnt);
  wr16(&disk[19], kTotalSec);
  wr16(&disk[22], kFatSec);
  disk[510] = 0x55; disk[511] = 0xaa;
  const uint32_t fatOff = kRes * kSec;
  const uint32_t rootOff = (kRes + kFatSec) * kSec;
  const uint32_t dataOff = kDataSec * kSec;
  wr16(&disk[fatOff + 2u * 2u], 0xffffu);   // cluster 2: IMAGE dir
  wr16(&disk[fatOff + 3u * 2u], 0xffffu);   // cluster 3: ADSP.MDT
  auto cOff = [&](uint32_t c) { return dataOff + (c - 2u) * kSec; };
  std::memcpy(&disk[rootOff], "IMAGE      ", 11);
  disk[rootOff + 11] = 0x10;   // directory
  wr16(&disk[rootOff + 26], 2u);
  std::memcpy(&disk[cOff(2u)], "ADSP    MDT", 11);
  disk[cOff(2u) + 11] = 0x20;
  wr16(&disk[cOff(2u) + 26], 3u);
  wr32(&disk[cOff(2u) + 28], 16u);
  std::memcpy(&disk[cOff(3u)], "HELLO_MUYU_ADSP!", 16);

  FatVolume vol = {};
  CHECK(fat_mount(&vol, disk.size(), memRead, &disk) == FatOk);
  FatFile ff = {};
  CHECK(fat_open(&vol, "image/adsp.mdt", &ff) == FatOk);
  CHECK(ff.size == 16u);
  char buf[17] = {};
  CHECK(fat_read(&vol, &ff, 0, buf, 16u) == FatOk);
  CHECK(std::strcmp(buf, "HELLO_MUYU_ADSP!") == 0);
}

// ----------------------------------------------------------------------------- 5. Full GLINK + PAN + UCSI loopback
struct GlinkBus {
  static constexpr uint32_t kFifoBytes = 0x4000u;
  std::vector<uint8_t> appsTxBuf = std::vector<uint8_t>(kFifoBytes, 0);
  std::vector<uint8_t> adspTxBuf = std::vector<uint8_t>(kFifoBytes, 0);
  uint32_t appsHead = 0, appsTail = 0;
  uint32_t adspHead = 0, adspTail = 0;
  int appsKicks = 0, adspKicks = 0;
};

struct SimAdsp {
  uint64_t nowMs = 1000;
  QcomGlink glink = {};
  QcomGlinkChannel *ch = nullptr;
  uint8_t storage[1024 * 8] = {};
  bool panEnabled = false;
  uint32_t panAcks = 0;
  // UCSI 2.0 state
  uint16_t version = kV2_0;
  uint32_t buffer = kBufferV2;
  uint32_t cci = 0;
  uint8_t msgIn[256] = {};
  uint64_t lastCtl = 0;
  bool connected = false, provider = false;
  uint8_t partner = kPartnerNone, mode = kModeNone;
  int orientation = 0;
  bool connPending = false;
  uint16_t change = 0;
  std::deque<std::vector<uint8_t>> out;
  bool silentPan = false;
};

void onAdspState(void *ctx, QcomGlinkChannel *, int up)
{
  auto *s = static_cast<SimAdsp *>(ctx);
  if (!up) {
    s->panEnabled = false;
    s->out.clear();
  }
}

void pushUcsiReadReply(SimAdsp *s)
{
  std::vector<uint8_t> m(kHeader + s->buffer + 4u, 0);
  put32(&m[0], kOwnerUcsi);
  put32(&m[4], kTypeRequest);
  put32(&m[8], kOpRead);
  m[kHeader + 0] = uint8_t(s->version);
  m[kHeader + 1] = uint8_t(s->version >> 8);
  uint32_t c = s->cci & ~0xfeu;
  if (s->connPending) c |= (1u << 1);
  put32(&m[kHeader + kMbCci], c);
  put32(&m[kHeader + kMbControl], uint32_t(s->lastCtl));
  put32(&m[kHeader + kMbControl + 4], uint32_t(s->lastCtl >> 32));
  for (uint32_t i = 0; i < 256u && kMbMessageIn + i < s->buffer; ++i) m[kHeader + kMbMessageIn + i] = s->msgIn[i];
  s->out.push_back(std::move(m));
}

void pushUcsiNotify(SimAdsp *s)
{
  std::vector<uint8_t> m(kHeader + 12u, 0);
  put32(&m[0], kOwnerUcsi);
  put32(&m[4], kTypeRequest);
  put32(&m[8], kOpNotify);
  put32(&m[12], s->cci | (s->connPending ? (1u << 1) : 0u));
  s->out.push_back(std::move(m));
}

void onAdspRx(void *ctx, QcomGlinkChannel *, const uint8_t *d, uint32_t len)
{
  auto *s = static_cast<SimAdsp *>(ctx);
  if (len < kHeader) return;
  const uint32_t owner = get32(d);
  const uint32_t op = get32(d + 8) & 0xffu;
  if (owner == kOwnerPan && op == kPanOpWrite && len >= 20u) {
    const uint32_t cmd = get32(d + 12);
    if (cmd == kPanCmdEnable) {
      if (s->silentPan) return;
      s->panEnabled = true;
    } else if (cmd == kPanCmdAck) {
      ++s->panAcks;
    }
    std::vector<uint8_t> reply(16, 0);
    put32(&reply[0], kOwnerPan);
    put32(&reply[4], kTypeRequest);
    put32(&reply[8], kPanOpWrite);
    put32(&reply[12], 0u);
    s->out.push_back(std::move(reply));
    return;
  }
  if (owner != kOwnerUcsi) return;
  if (op == kOpRead) {
    pushUcsiReadReply(s);
    return;
  }
  if (op == kOpWrite && len >= kHeader + 16u) {
    s->lastCtl = uint64_t(get32(d + kHeader + 8)) | (uint64_t(get32(d + kHeader + 12)) << 32);
    const uint8_t cmd = commandOf(s->lastCtl);
    std::vector<uint8_t> wrReply(16, 0);
    put32(&wrReply[0], kOwnerUcsi);
    put32(&wrReply[4], kTypeRequest);
    put32(&wrReply[8], kOpWrite);
    put32(&wrReply[12], 0u);
    s->out.push_back(std::move(wrReply));

    std::memset(s->msgIn, 0, sizeof s->msgIn);
    if (cmd == kPpmReset) {
      s->cci = kCciResetComplete;
    } else if (cmd == kAckCcCi) {
      if (s->lastCtl & kAckConnectorChange) s->connPending = false;
      s->cci = kCciAckComplete;
    } else if (cmd == kSetNotificationEnable) {
      s->cci = kCciCommandComplete;
    } else if (cmd == kGetCapability) {
      wr32(&s->msgIn[0], kAttrUsbPd | kAttrTypecCurrent);
      s->msgIn[4] = 1u;
      wr16(&s->msgIn[5], kFeatSetUom | kFeatAltModeDetails);
      s->msgIn[8] = 1u;
      s->cci = kCciCommandComplete | (16u << 8);
    } else if (cmd == kGetConnectorCapability) {
      wr16(&s->msgIn[0], kOpDrp | kOpUsb2 | kOpUsb3 | kCapProvider | kCapConsumer);
      s->cci = kCciCommandComplete | (2u << 8);
    } else if (cmd == kGetConnectorStatus) {
      const uint32_t w = s->change | (uint32_t(s->mode & 7u) << 16) | (uint32_t(s->connected) << 19) |
                         (uint32_t(s->provider) << 20) | (uint32_t(kPartnerFlagUsb) << 21) |
                         (uint32_t(s->partner & 7u) << 29);
      wr32(&s->msgIn[0], w);
      if (s->orientation) s->msgIn[10] |= (1u << 6);   // bit 86 reverse (CC2)
      s->change = 0;
      s->cci = kCciCommandComplete | (16u << 8);
    }
    pushUcsiNotify(s);
  }
}

void testGlinkAndPmicUcsiLoopback()
{
  GlinkBus bus;
  SimAdsp sim;
  PmicGlinkUcsi pmic;
  QcomGlink apps = {};
  uint8_t appsStorage[1024 * 8] = {};
  QcomGlinkChannel *appsCh = nullptr;

  qcom_glink_init(&apps, {&bus.appsTail, &bus.appsHead, bus.appsTxBuf.data(), GlinkBus::kFifoBytes},
                  {&bus.adspTail, &bus.adspHead, bus.adspTxBuf.data(), GlinkBus::kFifoBytes},
                  [](void *c) { ++static_cast<GlinkBus *>(c)->appsKicks; }, &bus);
  apps.dynamic_intents = 1u;

  qcom_glink_init(&sim.glink, {&bus.adspTail, &bus.adspHead, bus.adspTxBuf.data(), GlinkBus::kFifoBytes},
                  {&bus.appsTail, &bus.appsHead, bus.appsTxBuf.data(), GlinkBus::kFifoBytes},
                  [](void *c) { ++static_cast<GlinkBus *>(c)->adspKicks; }, &bus);
  sim.glink.dynamic_intents = 1u;

  struct AppsCtx {
    PmicGlinkUcsi *pmic;
    SimAdsp *sim;
  } ctx{&pmic, &sim};

  const QcomGlinkClient appsClient = {
      [](void *c, QcomGlinkChannel *, int up) {
        auto *a = static_cast<AppsCtx *>(c);
        a->pmic->onChannelState(up != 0, a->sim->nowMs);
      },
      [](void *c, QcomGlinkChannel *, const uint8_t *d, uint32_t l) {
        auto *a = static_cast<AppsCtx *>(c);
        a->pmic->receive(d, l, a->sim->nowMs);
      }};
  const QcomGlinkClient adspClient = {onAdspState, onAdspRx};

  appsCh = qcom_glink_channel(&apps, "PMIC_RTR_ADSP_APPS", 1024u, 8u, appsStorage, &appsClient, &ctx, 1);
  sim.ch = qcom_glink_channel(&sim.glink, "PMIC_RTR_ADSP_APPS", 1024u, 8u, sim.storage, &adspClient, &sim, 0);
  CHECK(appsCh != nullptr && sim.ch != nullptr);

  auto stepBoth = [&](int rounds, uint64_t advanceMs = 5) {
    for (int i = 0; i < rounds; ++i) {
      qcom_glink_poll(&apps);
      qcom_glink_poll(&sim.glink);
      pmic.tick(sim.nowMs);
      TxRequest req;
      if (pmic.takeRequest(req, sim.nowMs)) {
        const int rc = qcom_glink_send(&apps, appsCh, req.data, req.length);
        pmic.requestSent(rc == QcomGlinkOk, sim.nowMs);
      }
      while (!sim.out.empty() && sim.ch->up) {
        const auto &m = sim.out.front();
        if (qcom_glink_send(&sim.glink, sim.ch, m.data(), static_cast<uint32_t>(m.size())) == QcomGlinkOk) {
          sim.out.pop_front();
        } else {
          break;
        }
      }
      sim.nowMs += advanceMs;
    }
  };

  stepBoth(80, 10);
  PmicGlinkSnapshot s = pmic.snapshot();
  if (!s.ucsiReady) {
    std::printf("DIAG ucsi phase=%d step=%d fail=\"%s\" pan=%u cmds=%u err=%u timeouts=%u\n",
                int(pmic.ucsi.phase), int(pmic.ucsi.currentStep()), pmic.ucsi.failure,
                s.panEnabled, s.ucsiCommands, pmic.ucsi.count.errors, pmic.ucsi.count.timeouts);
  }
  CHECK(s.generation == 1u);
  CHECK(s.channelUp);
  CHECK(s.panEnabled);
  CHECK(s.ucsiReady);
  CHECK(s.ucsiVersion == kV2_0);
  CHECK(!s.ucsiConnected);

  // Send PAN_NOTIFY (CC2 reverse, kMuxUsb3) and check PAN_ACK + orientation=2
  {
    std::vector<uint8_t> pn(32, 0);
    put32(&pn[0], kOwnerPort);
    put32(&pn[4], kTypeRequest);
    put32(&pn[8], kOpPortNotify | (0xff01u << 16));
    for (unsigned n : {31u, 33u}) {
      auto malformed = pn;
      malformed.resize(n);
      sim.out.push_back(std::move(malformed));
      stepBoth(20);
      CHECK(!pmic.snapshot().panSeen);
    }
    const auto acked = sim.panAcks;
    pn[12] = 0;   // port 0
    pn[13] = 1;   // reverse (CC2)
    pn[14] = kMuxUsb3;
    sim.out.push_back(std::move(pn));
    stepBoth(20);
    s = pmic.snapshot();
    CHECK(s.panSeen && s.panNotifies == 3u && sim.panAcks == acked + 1 && s.panAcks == acked + 1);
    CHECK(s.panOrientation == 2u);
    CHECK(s.effectiveOrientation == 2u);
  }

  auto refresh = [&] {
    sim.connPending = true;
    sim.change = kChangeConnect | kChangePartner;
    pushUcsiNotify(&sim);
    stepBoth(30);
  };
  auto comboPan = [&](uint8_t cc) {
    std::vector<uint8_t> pn(32, 0);
    put32(&pn[0], kOwnerPort);
    put32(&pn[4], kTypeRequest);
    put32(&pn[8], kOpPortNotify | (0xff01u << 16));
    pn[13] = cc;
    pn[14] = kMuxUsb3Dp;
    pn[20] = 0xc4u; // pin D, HPD high and IRQ
    sim.out.push_back(std::move(pn));
    stepBoth(20);
  };
  // A delayed detached poll between early PAN and attach must not erase it.
  comboPan(0);
  refresh();
  CHECK(!pmic.snapshot().ucsiConnected && pmic.snapshot().panSeen);

  // Passive USB flash drive attach on CC1 (UFP, provider=true, 5V OTG)
  sim.connected = true;
  sim.provider = true;
  sim.partner = kPartnerUfp;
  sim.mode = kModeTypec3_0;
  sim.orientation = 0;   // normal (CC1)
  sim.connPending = true;
  sim.change = kChangeConnect | kChangePartner;
  pushUcsiNotify(&sim);
  stepBoth(30);
  s = pmic.snapshot();
  CHECK(s.ucsiConnected && s.ucsiProvider);
  CHECK(s.ucsiPartnerType == kPartnerUfp);
  CHECK(s.ucsiPowerMode == kModeTypec3_0);
  CHECK(s.ucsiOrientation == 1u);
  CHECK(s.effectiveOrientation == 1u);

  CHECK(s.panSeen && s.panMux == kMuxUsb3Dp && s.panOrientation == 1u);
  using pianousbhost::displayPortWitness;
  using pianousbhost::SinkPhase;
  CHECK(s.panDp == 0xc4u);
  auto dp = displayPortWitness(s, true);
  CHECK(dp.phase == SinkPhase::HpdHigh && dp.hpd && dp.lastIrq && dp.lanes == 2 && dp.pin == 4u);
  CHECK(displayPortWitness(s, false).phase == SinkPhase::Stale);
  auto conflict = s;
  conflict.panOrientation = 2;
  CHECK(displayPortWitness(conflict, true).phase == SinkPhase::Invalid);
  conflict = s;
  conflict.panSvid = 0x0101; // same low octet as 0xff01
  CHECK(displayPortWitness(conflict, true).phase == SinkPhase::Invalid);
  conflict = s;
  conflict.panMux = kMuxUsb3;
  CHECK(displayPortWitness(conflict, true).phase == SinkPhase::OtherMux);
  for (unsigned cc = 1; cc <= 2; ++cc) {
    for (unsigned m : {kMuxUsb3Dp, kMuxDp4}) {
      for (unsigned value = 0; value < 256u; ++value) {
        auto test = s;
        test.panOrientation = test.ucsiOrientation = uint8_t(cc);
        test.panMux = uint8_t(m);
        test.panDp = uint8_t(value);
        const auto v = displayPortWitness(test, true);
        const unsigned pin = value & 63;
        const bool valid = m == kMuxUsb3Dp ? pin == 4 : (pin == 3 || pin == 5);
        CHECK((v.phase == SinkPhase::HpdHigh) == (valid && (value & 64u)));
        CHECK((v.phase == SinkPhase::HpdLow) == !(value & 64u));
        CHECK((v.lanes > 0) == (v.phase == SinkPhase::HpdHigh));
      }
    }
  }
  const auto firstEpoch = s.epoch;
  comboPan(0);
  refresh();
  CHECK(pmic.snapshot().epoch == firstEpoch && pmic.snapshot().panSeen);
  // A change of data role does not remove the shared DP route.
  sim.partner = kPartnerDfp;
  refresh();
  CHECK(pmic.snapshot().panSeen && pmic.snapshot().panMux == kMuxUsb3Dp);
  // The new orientation may be delivered first by either source.
  comboPan(1);
  sim.orientation = 1;
  refresh();
  CHECK(pmic.snapshot().panSeen && pmic.snapshot().panOrientation == 2u);
  sim.orientation = 0;
  refresh();
  CHECK(!pmic.snapshot().panSeen);
  const auto flipEpoch = pmic.snapshot().epoch;
  comboPan(0);
  CHECK(pmic.snapshot().epoch == flipEpoch && pmic.snapshot().panOrientation == 1u);

  // Unplug
  sim.connected = false;
  sim.provider = false;
  sim.partner = kPartnerNone;
  sim.connPending = true;
  sim.change = kChangeConnect;
  pushUcsiNotify(&sim);
  stepBoth(30);
  s = pmic.snapshot();
  CHECK(!s.ucsiConnected && !s.ucsiProvider && !s.panSeen);
  CHECK(!s.panDp && displayPortWitness(s, true).phase == SinkPhase::Detached);
  CHECK(!displayPortWitness(s, true).lastIrq && !displayPortWitness(s, true).hpd);
  comboPan(1);
  sim.nowMs += 3001;
  refresh();
  CHECK(!pmic.snapshot().panSeen);

  // MCA 0x800a message ignored cleanly
  {
    std::vector<uint8_t> mca(16, 0);
    put32(&mca[0], kOwnerMca);
    put32(&mca[4], 2u);
    put32(&mca[8], 0u);
    sim.out.push_back(std::move(mca));
    stepBoth(10);
    CHECK(pmic.snapshot().mcaMessages == 1u);
  }

  // Channel drop & generation 2 re-handshake
  pmic.onChannelState(false, sim.nowMs);
  CHECK(!pmic.snapshot().channelUp && !pmic.snapshot().ucsiReady);
  pmic.onChannelState(true, sim.nowMs);
  TxRequest req2;
  CHECK(pmic.snapshot().generation == 2u);
  CHECK(pmic.takeRequest(req2, sim.nowMs) && req2.length == kPanRequestBytes && get32(req2.data) == kOwnerPan);

  // Standalone PmicGlinkUcsi silent PAN timeout test (2000 ms -> UCSI starts anyway)
  {
    PmicGlinkUcsi p2;
    p2.onChannelState(true, 100u);
    TxRequest req;
    CHECK(p2.takeRequest(req, 100u) && get32(req.data + 12) == kPanCmdEnable);
    p2.requestSent(true, 100u);
    CHECK(p2.deadline(100u) == 2100u);
    p2.tick(2099u);
    CHECK(!p2.panSilent && !p2.takeRequest(req, 2099u));
    p2.tick(2100u);
    CHECK(p2.panSilent);
    CHECK(p2.takeRequest(req, 2100u) && get32(req.data) == kOwnerUcsi);
  }
}

}  // namespace

int main()
{
  testSmemAndSmp2p();
  testQmp();
  testRpmh();
  testMdtAndFat();
  testGlinkAndPmicUcsiLoopback();
  if (failures) {
    std::printf("pmic_glink_ucsi_host: %d FAILURE(S)\n", failures);
    return 1;
  }
  std::printf("pmic_glink_ucsi_host: all passed\n");
  return 0;
}
