// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for MuyuAdspCore FastRPC reverse file service:
// SensorsPack.c, SensorsLoad.c, SensorsArena.c (with SAR_CHECK), SensorsRpc.c.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
#include "MuyuAdspHw.h"
#include "MuyuSensorsBoard.h"
#include "SensorsArena.h"
#include "SensorsLoad.h"
#include "SensorsPack.h"
#include "SensorsRpc.h"
}

static uint64_t gArenaStart = 0, gArenaEnd = 0;
static int gSarDepth = 0;
extern "C" void sar_enter(void) { gSarDepth++; }
extern "C" void sar_leave(void) { assert(gSarDepth > 0); gSarDepth--; }
extern "C" void sar_access(const volatile void *address, unsigned bytes) {
  const uint64_t p = (uint64_t)(uintptr_t)address;
  assert(gSarDepth > 0);
  assert(bytes == 1 || bytes == 4 || bytes == 8);
  assert((p & (bytes - 1u)) == 0);
  assert(p >= gArenaStart && p + bytes <= gArenaEnd);
}

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get64(const uint8_t *p) {
  return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}
static void put32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

struct MockDsp {
  SsrCore *core = nullptr;
  uint64_t now = 1000;
  std::vector<uint8_t> packBytes;
  std::vector<uint8_t> allocBuf = std::vector<uint8_t>(65536, 0);
  size_t allocOff = 0;
  int tellable = 1;
  int failAllInit2 = 0;
  int failFirstInit2 = 0;
  int attaches = 0;
  int releases = 0;
  int opens = 0;
  int registers = 0;
  int closes = 0;
  int init2s = 0;
  int next2s = 0;
  uint32_t lastFrameCtx = 0;
  bool abortOnOpen = false;
  bool disconnectNext = false, replyBeforeDisconnect = false;
  unsigned sends = 0, refuseAt = 0, staleSends = 0;
  bool replaceLink = false, reopenLater = false;
  unsigned interrupted = 0;
  bool testSink = false;
  uint32_t abortCount = 0;
  std::vector<uint8_t> arena;
  uint64_t arenaPa = PS_ARENA_DEFAULT;

  static void appendBuf(std::vector<uint8_t> &b, const void *data, uint32_t len) {
    size_t p = b.size();
    b.resize(p + 4, 0);
    put32(b.data() + p, len);
    if (!len) return;
    size_t aligned = (b.size() + 7u) & ~7u;
    b.resize(aligned + len, 0);
    memcpy(b.data() + aligned, data, len);
  }

  static void appendOutLen(std::vector<uint8_t> &b, uint32_t len) {
    size_t p = b.size();
    b.resize(p + 4, 0);
    put32(b.data() + p, len);
  }

  static uint32_t makeSc(uint32_t method, uint32_t inC, uint32_t outC) {
    return (method << 24) | (inC << 16) | (outC << 8);
  }

  static std::vector<uint8_t> makeFopenBlob(const char *path, const char *mode) {
    uint32_t pl = (uint32_t)strlen(path) + 1u;
    uint32_t ml = (uint32_t)strlen(mode) + 1u;
    uint8_t hdr[8];
    put32(hdr, pl);
    put32(hdr + 4, ml);
    std::vector<uint8_t> b;
    appendBuf(b, hdr, 8);
    appendBuf(b, path, pl);
    appendBuf(b, mode, ml);
    appendOutLen(b, 4);
    return b;
  }

  static std::vector<uint8_t> makeFwriteBlob(uint32_t fd, const char *data, uint32_t len) {
    uint8_t hdr[8];
    put32(hdr, fd);
    put32(hdr + 4, len);
    std::vector<uint8_t> b;
    appendBuf(b, hdr, 8);
    appendBuf(b, data, len);
    appendOutLen(b, 8);
    return b;
  }

  static std::vector<uint8_t> makeFcloseBlob(uint32_t fd) {
    uint8_t hdr[4];
    put32(hdr, fd);
    std::vector<uint8_t> b;
    appendBuf(b, hdr, 4);
    return b;
  }

  static std::vector<uint8_t> makeFremoveBlob(const char *path) {
    uint32_t pl = (uint32_t)strlen(path) + 1u;
    uint8_t hdr[4];
    put32(hdr, pl);
    std::vector<uint8_t> b;
    appendBuf(b, hdr, 4);
    appendBuf(b, path, pl);
    return b;
  }

  static void setNextHandleCall(std::vector<uint8_t> &arena, uint32_t handle, uint32_t sc, const std::vector<uint8_t> &blob) {
    memcpy(arena.data() + 0x1000, blob.data(), blob.size());
    put32(arena.data() + 0x800, 0x77);
    put32(arena.data() + 0x804, handle);
    put32(arena.data() + 0x808, sc);
    put32(arena.data() + 0x80c, (uint32_t)blob.size());
  }

  void reply(uint64_t ctx, int32_t rv) {
    uint8_t rsp[12];
    for (int i = 0; i < 8; ++i) rsp[i] = (uint8_t)(ctx >> (8 * i));
    put32(rsp + 8, (uint32_t)rv);
    ssr_core_receive(core, rsp, sizeof(rsp));
  }

  int handleSend(const uint8_t *msg, uint32_t len) {
    assert(len == SSR_MESSAGE);
    const uint64_t ctx = get64(msg + 8);
    const uint32_t handle = get32(msg + 16);
    const uint32_t sc = get32(msg + 20);
    const uint32_t method = (sc >> 24) & 0x1fu;
    const uint64_t addr = get64(msg + 24);
    const uint64_t size = get64(msg + 32);
    assert(size == 0x1000 && (addr >> 32) == PS_CONTEXT_BANK);
    if (handle == 1 && method == 0) {
      attaches++;
      reply(ctx, 0);
      return 0;
    }
    if (handle == 1 && method == 1) {
      releases++;
      reply(ctx, 0);
      return 0;
    }
    if (handle == 0 && method == 0) {
      opens++;
      if (abortOnOpen && abortCount++ == 0) {
        ssr_core_abort(core, "test abort before listen");
        return -1;
      }
      put32(arena.data() + 0x800, 0x42);
      put32(arena.data() + 0x804, 0);
      reply(ctx, 0);
      return 0;
    }
    if (handle == 0x42 && method == 0) {
      registers++;
      reply(ctx, 0);
      return 0;
    }
    if (handle == 0 && method == 1) {
      closes++;
      reply(ctx, 0);
      return 0;
    }
    if (handle == 3 && method == 3) {
      init2s++;
      lastFrameCtx = (uint32_t)ctx;
      if (failAllInit2 || (failFirstInit2 && init2s == 1)) {
        reply(ctx, SSR_EBADPARM);
      } else {
        reply(ctx, 0);
      }
      return 0;
    }
    if (handle == 3 && method == 4) {
      next2s++;
      if (disconnectNext) return 0; // accepted, next2 intentionally has no timeout
      // Verify first next2 call triggers clean stop once tested
      if (next2s == 1) {
        // Ask remotectl open("apps_std") using SensorsRpc.c packed layout:
        // in0: u32 len=8, pad4, 8 bytes {len(name), len(err)}
        // in1: u32 len=9, pad7, 9 bytes "apps_std\0"
        // out lengths (unaligned right after in1): u32 8, u32 64
        const char *name = "apps_std";
        uint8_t *inBlob = arena.data() + 0x1000;
        memset(inBlob, 0, 64);
        uint32_t p = 0;
        put32(inBlob + p, 8); p = (p + 4 + 7) & ~7u;
        put32(inBlob + p, 9);
        put32(inBlob + p + 4, 64); p += 8;
        put32(inBlob + p, 9); p = (p + 4 + 7) & ~7u;
        memcpy(inBlob + p, name, 9); p += 9;
        put32(inBlob + p, 8); p += 4;
        put32(inBlob + p, 64); p += 4;
        put32(arena.data() + 0x800, 0x77);
        put32(arena.data() + 0x804, 0);
        put32(arena.data() + 0x808, (2u << 16) | (2u << 8)); // remotectl open: m=0, in=2, out=2
        put32(arena.data() + 0x80c, p);
        reply(ctx, 0);
        return 0;
      }
      // After remotectl open("apps_std") answered, verify out blob and stop (or run sink tests)
      if (!testSink) {
        assert(core->result == 0);
        assert(get32(arena.data() + 0x10000 + 8) == 1u); // kLocalStd handle
        ssr_core_abort(core, "done serving");
        reply(ctx, 0);
        return 0;
      }
      const char *dirPath = "/mnt/vendor/persist/sensors/registry/registry/DIR";
      const char *otherPath = "/mnt/vendor/persist/sensors/registry/registry/OTHER";
      if (next2s == 2) {
        assert(core->result == 0 && get32(arena.data() + 0x10000 + 8) == 1u);
        setNextHandleCall(arena, 1u, makeSc(0, 3, 1), makeFopenBlob(dirPath, "w"));
      } else if (next2s == 3) {
        assert(core->result == SSR_OK && get32(arena.data() + 0x10000 + 8) == 99u);
        setNextHandleCall(arena, 1u, makeSc(5, 2, 1), makeFwriteBlob(99u, "probe", 5u));
      } else if (next2s == 4) {
        assert(core->result == SSR_OK && get32(arena.data() + 0x10000 + 8) == 5u);
        setNextHandleCall(arena, 1u, makeSc(3, 1, 0), makeFcloseBlob(99u));
      } else if (next2s == 5) {
        assert(core->result == SSR_OK);
        setNextHandleCall(arena, 1u, makeSc(24, 2, 0), makeFremoveBlob(dirPath));
      } else if (next2s == 6) {
        assert(core->result == SSR_OK && core->status.refused == 0);
        setNextHandleCall(arena, 1u, makeSc(0, 3, 1), makeFopenBlob(otherPath, "w"));
      } else if (next2s == 7) {
        assert(core->result == SSR_EUNSUPPORTED && core->status.refused == 1);
        setNextHandleCall(arena, 1u, makeSc(5, 2, 1), makeFwriteBlob(16u, "nope", 4u));
      } else if (next2s == 8) {
        assert(core->result == SSR_EUNSUPPORTED && core->status.refused == 2);
        setNextHandleCall(arena, 1u, makeSc(24, 2, 0), makeFremoveBlob(otherPath));
      } else if (next2s == 9) {
        assert(core->result == SSR_EUNSUPPORTED && core->status.refused == 3);
        memset(arena.data() + 0x800, 0, 16);
        ssr_core_abort(core, "done sink tests");
        reply(ctx, SSR_EINTERRUPTED);
        return 0;
      }
      reply(ctx, 0);
      return 0;
    }
    assert(false && "unexpected FastRPC call");
    return -1;
  }
};

static uint64_t mockNow(void *ctx) { return static_cast<MockDsp *>(ctx)->now; }
static int mockSend(void *ctx, const uint8_t *m, uint32_t n) {
  auto &d = *static_cast<MockDsp *>(ctx);
  if (++d.sends == d.refuseAt) {
    // A channel can close while ssrSend has released its lock to wait for credit.
    if (d.replaceLink) {
      ssr_core_channel(d.core, 0);
      if (!d.reopenLater) ssr_core_channel(d.core, 1);
    }
    return -1;
  }
  if (d.core->link_changes != d.core->seen_changes) {
    ++d.staleSends;
    return -1;
  }
  return d.handleSend(m, n);
}
static void mockWait(void *ctx, uint32_t ms) {
  auto &d = *static_cast<MockDsp *>(ctx);
  d.now += ms ? ms : 1;
  if (d.reopenLater && !d.core->link_up) {
    d.reopenLater = false;
    ssr_core_channel(d.core, 1);
  }
  if (d.disconnectNext && d.next2s && d.core->expected_ctx) {
    const uint64_t id = d.core->expected_ctx;
    assert(++d.interrupted == 1);
    if (d.replyBeforeDisconnect) d.reply(id, 0);
    ssr_core_channel(d.core, 0);
    d.reply(id, 0); // arriving after the terminal wake cannot complete the old call
  }
}
static int mockPrepare(void *) { return 0; }
static int mockPackSize(void *ctx, uint64_t *sz) {
  auto *d = static_cast<MockDsp *>(ctx);
  if (d->packBytes.empty()) return SsrPackAbsent;
  *sz = d->packBytes.size();
  return SsrPackOk;
}
static int mockPackRead(void *ctx, uint64_t off, void *to, uint32_t len) {
  auto *d = static_cast<MockDsp *>(ctx);
  if (off + len > d->packBytes.size()) return -1;
  memcpy(to, d->packBytes.data() + off, len);
  return 0;
}
static void *mockAlloc(void *ctx, uint32_t bytes) {
  auto *d = static_cast<MockDsp *>(ctx);
  bytes = (bytes + 7u) & ~7u;
  if (d->allocOff + bytes > d->allocBuf.size()) return nullptr;
  void *p = d->allocBuf.data() + d->allocOff;
  d->allocOff += bytes;
  return p;
}
static int mockTellable(void *ctx) { return static_cast<MockDsp *>(ctx)->tellable; }

static std::vector<uint8_t> makeMiniPack() {
  const char *paths[] = {
      "/", "/.muyu", "/.muyu/library_path",
      "/odm", "/odm/etc", "/odm/etc/sensors", "/odm/etc/sensors/config",
      "/odm/etc/sensors/config/json.lst",
      "/sys", "/sys/devices", "/sys/devices/soc0", "/sys/devices/soc0/soc_id",
      "/vendor", "/vendor/etc", "/vendor/etc/sensors", "/vendor/etc/sensors/sns_reg_config",
      "/mnt", "/mnt/vendor", "/mnt/vendor/persist", "/mnt/vendor/persist/sensors",
      "/mnt/vendor/persist/sensors/registry", "/mnt/vendor/persist/sensors/registry/registry",
      "/mnt/vendor/persist/sensors/registry/registry/a.json",
  };
  std::vector<const char *> sorted(paths, paths + sizeof(paths) / sizeof(paths[0]));
  std::sort(sorted.begin(), sorted.end(), [](const char *a, const char *b) { return strcmp(a, b) < 0; });
  std::vector<uint8_t> names;
  std::vector<uint32_t> nameOffs;
  for (auto *s : sorted) {
    nameOffs.push_back((uint32_t)names.size());
    size_t l = strlen(s) + 1;
    names.insert(names.end(), s, s + l);
  }
  const uint32_t count = (uint32_t)sorted.size();
  uint32_t at = SSP_HEADER + count * SSP_ENTRY + (uint32_t)names.size();
  std::vector<uint8_t> table(count * SSP_ENTRY, 0), data;
  for (uint32_t i = 0; i < count; ++i) {
    const char *s = sorted[i];
    bool isFile = strstr(s, "library_path") || strstr(s, "json.lst") ||
                  strstr(s, "soc_id") || strstr(s, "sns_reg_config") || strstr(s, "a.json");
    uint8_t *e = table.data() + i * SSP_ENTRY;
    if (!isFile) {
      put32(e + 16, nameOffs[i]);
      put32(e + 20, SSP_DIRECTORY);
    } else {
      const char *body = strstr(s, "library_path") ? "/odm/lib/rfsa/adsp\n" : "ok\n";
      uint32_t blen = (uint32_t)strlen(body);
      put32(e + 0, at);
      put32(e + 8, blen);
      put32(e + 16, nameOffs[i]);
      put32(e + 20, 0);
      data.insert(data.end(), body, body + blen);
      at += blen;
    }
  }
  std::vector<uint8_t> head = table;
  head.insert(head.end(), names.begin(), names.end());
  uint32_t sum = 0;
  for (uint8_t b : head) sum += b;
  std::vector<uint8_t> out(SSP_HEADER, 0);
  memcpy(out.data(), "SSCPACK1", 8);
  put32(out.data() + 8, count);
  put32(out.data() + 12, (uint32_t)names.size());
  put32(out.data() + 16, at);
  put32(out.data() + 24, sum);
  out.insert(out.end(), head.begin(), head.end());
  out.insert(out.end(), data.begin(), data.end());
  return out;
}

static void runMock(MockDsp &dsp, SsrCore &core, int noLadder = 0) {
  static std::vector<uint8_t> bounce(SSR_BOUNCE, 0);
  static std::vector<uint8_t> shadow(SSR_SHADOW_BYTES, 0);
  dsp.arena.assign(SSR_ARENA_BYTES, 0);
  gArenaStart = (uint64_t)(uintptr_t)dsp.arena.data();
  gArenaEnd = gArenaStart + dsp.arena.size();
  SsrOps ops = {&dsp, mockNow, mockSend, mockWait, nullptr, nullptr,
                mockPrepare, mockPackSize, mockPackRead, mockAlloc, nullptr, mockTellable};
  SsrConfig cfg = {};
  cfg.arena = dsp.arena.data();
  cfg.arena_pa = dsp.arenaPa;
  cfg.arena_size = SSR_ARENA_BYTES;
  cfg.bounce = bounce.data();
  cfg.process = 5;
  cfg.bank = PS_CONTEXT_BANK;
  cfg.no_ladder = noLadder;
  cfg.shadow = shadow.data();
  memset(&core, 0, sizeof(core));
  dsp.core = &core;
  ssr_core_init(&core, &ops, &cfg);
  ssr_core_channel(&core, 1);
  for (int i = 0; i < 64; ++i) {
    if (!ssr_core_step(&core)) break;
  }
}

static void responseOwnership() {
  SsrCore core{};
  MockDsp peer;
  peer.core = &core;
  ssr_core_channel(&core, 1);
  for (unsigned i = 0; i < 2000; ++i) {
    const uint64_t id = ((uint64_t)(1 + i % 255u) << 8) | SSR_PD_SENSORS;
    core.expected_ctx = id;
    peer.reply(id + 256, -9);
    assert(core.responses == i && core.expected_ctx == id);
    peer.reply(id, (int32_t)i);
    peer.reply(id + 256, -10);
    peer.reply(id, -11);
    assert(!core.expected_ctx && core.responses == i + 1 && core.response_ctx == id);
    assert(core.response_value == (int32_t)i);
  }
  assert(core.unmatched == 6000);
  core.expected_ctx = 0x102u;
  ssr_core_receive(&core, nullptr, 0);
  assert(core.short_responses == 1 && core.expected_ctx == 0x102u);
  ssr_core_channel(&core, 0);
  peer.reply(0x102u, 0);
  assert(!core.expected_ctx && core.responses == 2000 && core.unmatched == 6001);
}

int main() {
  responseOwnership();
  // 1. Board constants sanity: 0xF3800000 (first 8 MiB of trust_ui_vm_region@f3800000,
  //    68 MiB HLOS CMA) is 8 MiB-aligned, < 4 GiB, HLOS-owned (not TZ/HYP XPU-locked),
  //    held out of XNU pmap (pmap_valid_address == 0) by MuyuMemoryFdt.c and listed in
  //    PianoExtraRam::kNever[], and strictly disjoint from CDSP PAS (0x99900000..0x9AD80000),
  //    boards/muyu/muyu.dts & MuyuBoardReserved.h, ExtraRam, and active subsystem carveouts.
  assert(PS_CONTEXT_BANK == 5u);
  assert(PS_STREAM_A == 0x1005u && PS_STREAM_A_MASK == 0x80u);
  assert(PS_STREAM_B == 0x1045u && PS_STREAM_B_MASK == 0x20u);
  assert(PS_ARENA_DEFAULT == 0xF3800000ULL);
  assert((PS_ARENA_DEFAULT & 0x1fffffULL) == 0ULL); // 2 MiB aligned (8 MiB aligned)
  assert((PS_ARENA_DEFAULT & 0xfffULL) == 0ULL);
  assert(PS_ARENA_DEFAULT + SSR_ARENA_BYTES <= 0x100000000ULL);
  assert(PS_ARENA_DEFAULT >= 0x10000000ULL);        // inside compute_cb12 IOVA pool
  assert(PS_ARENA_DEFAULT >= PS_ARENA_POOL_BASE &&
         PS_ARENA_DEFAULT + SSR_ARENA_BYTES <= PS_ARENA_POOL_BASE + PS_ARENA_POOL_BYTES);
  struct PhysSpan {
    uint64_t base;
    uint64_t size;
    bool unmappedInXnu;
  };
  const auto rangesDisjoint = [](uint64_t a0, uint64_t asz, uint64_t b0, uint64_t bsz) {
    return (a0 + asz <= b0) || (b0 + bsz <= a0);
  };
  const auto rangeInside = [](uint64_t a0, uint64_t asz, uint64_t b0, uint64_t bsz) {
    return a0 >= b0 && a0 + asz <= b0 + bsz;
  };
  // Verified live SM8635 reserved intervals where XNU pmap_valid_address == 0
  // (fdt.dts flat_static + boards/muyu/muyu.dts + boot/darwin/muyu/MuyuBoardReserved.h).
  const PhysSpan kXnuUnmappedReserved[] = {
      {0x80000000ULL, 0x00e00000ULL, true}, // gunyah-hyp@80000000 (muyu.dts / MuyuBoardReserved.h)
      {0x82800000ULL, 0x02000000ULL, true}, // qdss_apps_region@82800000 (reusable, held out of XNU)
      {0x9899c000ULL, 0x00800000ULL, true}, // video_region@9899c000 (Iris VPU)
      {0x9919c000ULL, 0x00700000ULL, true}, // cvp_region@9919c000 (Stage 0 mailbox)
      {PS_CDSP_BASE, PS_CDSP_BYTES, true},  // cdsp_region@99900000 (CDSP PAS)
      {PS_CDSP_DTB_BASE, PS_CDSP_DTB_BYTES, true}, // q6_cdsp_dtb_region@9ad00000 (CDSP DTB PAS)
      {0x9B300000ULL, 0x00800000ULL, true}, // camera_region@9b300000
      {MUYU_ADSP_IMAGE_BASE, MUYU_ADSP_IMAGE_SIZE, true}, // adspslpi_region@9d400000
      {MUYU_ADSP_DTB_BASE, MUYU_ADSP_DTB_SIZE, true},     // q6_adsp_dtb_region@a1900000
      {0xA7000000ULL, 0x00100000ULL, true}, // ramoops@a7000000 (muyu.dts / MuyuBoardReserved.h)
      {0xA7100000ULL, 0x00300000ULL, true}, // uefi-fd@a7100000 (muyu.dts / MuyuBoardReserved.h)
      {0xD8000000ULL, 0x09d40000ULL, true}, // xbl_sc + cpucp_fw + qtee + tatags + dare_tz
      {0xE3940000ULL, 0x02b00000ULL, true}, // framebuffer@e3940000 (muyu.dts / MuyuBoardReserved.h)
      {PS_ARENA_POOL_BASE, PS_ARENA_POOL_BYTES, true}, // trust_ui_vm_region@f3800000 (68 MiB HLOS CMA)
      {0xF7C00000ULL, 0x04c00000ULL, true}, // oem_vm_region@f7c00000 (76 MiB HLOS CMA)
      {0xFF800000ULL, 0x00380000ULL, true}, // llcc-lpi@ff800000 (muyu.dts / MuyuBoardReserved.h)
  };
  // XNU-adopted Region0 outside DRAM spans (darwinboot-memory-outside -> pmap_valid_address != 0),
  // including disabled wpss_region@9bb00000..9d400000 and r0-post-splash/r0-post-vm flanking
  // trust_ui_vm_region@f3800000.
  const PhysSpan kXnuOutsideMapped[] = {
      {0x9989c000ULL, 0x00064000ULL, false}, // System RAM below cdsp_region
      {0x9AD80000ULL, 0x00580000ULL, false}, // System RAM between q6_cdsp_dtb and camera_region
      {0x9BB00000ULL, 0x01900000ULL, false}, // disabled wpss_region granted as HLOS System RAM
      {0xE6440000ULL, 0x0d3c0000ULL, false}, // ABL_Boot8 / r0-post-splash (ends exactly at 0xF3800000)
      {0xFC800000ULL, 0x03000000ULL, false}, // ABL_Boot9 / r0-post-vm (starts at 0xFC800000)
  };
  const auto simPmapValid = [&](uint64_t pa) -> bool {
    for (const auto &r : kXnuOutsideMapped) {
      if (pa >= r.base && pa < r.base + r.size) return true;
    }
    return false;
  };
  // PS_ARENA_DEFAULT must lie inside an XNU-unmapped (pmap_valid_address == 0) reserved region.
  bool inUnmapped = false;
  for (const auto &r : kXnuUnmappedReserved) {
    if (r.unmappedInXnu && rangeInside(PS_ARENA_DEFAULT, SSR_ARENA_BYTES, r.base, r.size)) {
      inUnmapped = true;
    }
  }
  assert(inUnmapped);
  assert(!simPmapValid(PS_ARENA_DEFAULT));
  assert(!simPmapValid(PS_ARENA_DEFAULT + SSR_ARENA_BYTES - 1u));
  // Disabled wpss_region (0x9BC00000) is System RAM (pmap_valid_address != 0) and must fail step2 check.
  assert(simPmapValid(0x9BC00000ULL) && simPmapValid(0x9BC00000ULL + SSR_ARENA_BYTES - 1u));
  assert(muyu_sensors_arena_check(0x9BC00000ULL, SSR_ARENA_BYTES, 0, 1, 1) == MUYU_ARENA_ERR_PMAP);
  assert(muyu_sensors_arena_check(0x9BC00000ULL, SSR_ARENA_BYTES, 1, 1, 1) == MUYU_ARENA_ERR_PMAP);
  // PS_ARENA_DEFAULT must not collide with CDSP, muyu.dts/MuyuBoardReserved.h, or any other carveout.
  for (const auto &r : kXnuUnmappedReserved) {
    if (r.base == PS_ARENA_POOL_BASE) continue;
    assert(rangesDisjoint(PS_ARENA_DEFAULT, SSR_ARENA_BYTES, r.base, r.size));
  }
  for (const auto &r : kXnuOutsideMapped) {
    assert(rangesDisjoint(PS_ARENA_DEFAULT, SSR_ARENA_BYTES, r.base, r.size));
  }
  // CDSP conflict guard: default 0xF3800000 passes with muyu-cdsp=0 and muyu-cdsp=1;
  // any arena overlapping 0x99900000..0x9AD80000 is unconditionally refused when muyu-cdsp=1.
  assert(!muyu_sensors_arena_conflicts_cdsp(PS_ARENA_DEFAULT, SSR_ARENA_BYTES));
  assert(muyu_sensors_arena_check(PS_ARENA_DEFAULT, SSR_ARENA_BYTES, 0, 0, 0) == MUYU_ARENA_OK);
  assert(muyu_sensors_arena_check(PS_ARENA_DEFAULT, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_OK);
  assert(muyu_sensors_arena_conflicts_cdsp(0x99900000ULL, SSR_ARENA_BYTES));
  assert(muyu_sensors_arena_conflicts_cdsp(0x9A500000ULL, SSR_ARENA_BYTES));
  assert(muyu_sensors_arena_conflicts_cdsp(0x9AC00000ULL, SSR_ARENA_BYTES)); // straddles cdsp + cdsp_dtb
  assert(muyu_sensors_arena_conflicts_cdsp(0x9AD00000ULL, SSR_ARENA_BYTES)); // q6_cdsp_dtb_region
  assert(muyu_sensors_arena_conflicts_cdsp(0x99200000ULL, SSR_ARENA_BYTES)); // tail overlaps 0x99900000
  assert(!muyu_sensors_arena_conflicts_cdsp(0x9AD80000ULL, SSR_ARENA_BYTES)); // immediately after DTB
  assert(muyu_sensors_arena_check(0x99900000ULL, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_ERR_CDSP);
  assert(muyu_sensors_arena_check(0x9AD00000ULL, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_ERR_CDSP);
  assert(muyu_sensors_arena_check(0x99900000ULL, SSR_ARENA_BYTES, 0, 0, 0) == MUYU_ARENA_OK);
  // Boundary / overflow / alignment / >= 4 GiB rejections.
  assert(muyu_sensors_arena_check(0ULL, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_ERR_RANGE);
  assert(muyu_sensors_arena_check(0xF3800100ULL, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_ERR_RANGE);
  assert(muyu_sensors_arena_check(0x100000000ULL, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_ERR_RANGE);
  assert(muyu_sensors_arena_check(0xFFC00000ULL, SSR_ARENA_BYTES, 1, 0, 0) == MUYU_ARENA_ERR_RANGE);

  // 2. Pack lookup, aliases, and path traversal rejection
  auto mini = makeMiniPack();
  SspHeader h = {};
  SspPack pk = {};
  assert(ssp_header(mini.data(), (uint32_t)mini.size(), &h) == 0);
  assert(ssp_open(&pk, &h, mini.data() + SSP_HEADER) == 0);
  assert((sl_contents(&pk) & (SL_HAS_REG_CONFIG | SL_HAS_JSON_LIST | SL_HAS_REGISTRY | SL_HAS_SOC0)) ==
         (SL_HAS_REG_CONFIG | SL_HAS_JSON_LIST | SL_HAS_REGISTRY | SL_HAS_SOC0));
  char canon[SSP_PATH];
  assert(ssp_path("/persist/sensors/registry/registry/a.json", 42, canon, sizeof(canon)) > 0);
  assert(strcmp(canon, "/mnt/vendor/persist/sensors/registry/registry/a.json") == 0);
  assert(ssp_path("/system/vendor/etc/sensors/sns_reg_config", 42, canon, sizeof(canon)) > 0);
  assert(strcmp(canon, "/vendor/etc/sensors/sns_reg_config") == 0);
  assert(ssp_path("/vendor/../secret", 17, canon, sizeof(canon)) < 0);

  // 3. Full bring-up with framing ladder (init2 fails on meta, passes on meta+ctx4)
  {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.failFirstInit2 = 1;
    runMock(d, core);
    assert(d.attaches == 1 && d.opens == 1 && d.registers == 1 && d.closes == 1);
    assert(d.init2s == 2 && d.next2s == 2);
    printf("Mock bring-up OK: attaches=%d opens=%d reg=%d close=%d init2=%d next2=%d rel=%d frame=0x%x\n",
           d.attaches, d.opens, d.registers, d.closes, d.init2s, d.next2s, d.releases, core.status.frame);
    assert(d.releases == 1 && core.status.release == SSR_RELEASE_DONE);
    assert(core.status.frame == (SSR_FRAME_META | SSR_FRAME_CTX4));
  }

  // 4. Exhausted init2 ladder -> mandatory release (sns_watchdog 59 s rule)
  {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.failAllInit2 = 1;
    runMock(d, core);
    assert(d.attaches == 1 && d.releases == 1);
    assert(core.status.release == SSR_RELEASE_DONE);
  }

  // 5. Abort between attach and listen with tellable=1 -> release sent
  {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.abortOnOpen = true;
    d.tellable = 1;
    runMock(d, core);
    assert(d.attaches == 1 && d.releases == 1);
    assert(core.status.release == SSR_RELEASE_DONE);
  }

  // 6. Abort with tellable=0 (dying DSP) -> release withheld
  {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.abortOnOpen = true;
    d.tellable = 0;
    runMock(d, core);
    assert(d.attaches == 1 && d.releases == 0);
    assert(core.status.release == SSR_RELEASE_WITHHELD);
  }

  for (bool ready : {false, true}) {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.disconnectNext = true;
    d.replyBeforeDisconnect = ready;
    runMock(d, core);
    assert(d.next2s == 1 && d.interrupted == 1 && !d.releases);
    assert(!core.expected_ctx && !core.link_up && !core.attached && core.unmatched == 1);
    assert(core.status.stage == SsrStChannel && !core.status.calls);
  }

  // Rotate the link during each unsent operation from attach through
  // next2. Only the new generation may receive a fresh attach. Stop the
  // recovered session with the ordinary disconnect while waiting for next2.
  for (unsigned op = 1; op <= 6; ++op) for (bool later : {false, true}) {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.refuseAt = op;
    d.replaceLink = true;
    d.reopenLater = later;
    d.disconnectNext = true;
    runMock(d, core);
    assert(d.next2s == 1 && d.interrupted == 1 && d.attaches == (op == 1 ? 1 : 2));
    assert(!d.releases && !d.staleSends && !core.expected_ctx && !core.attached);
    assert(core.status.stage == SsrStChannel && core.status.release == SSR_RELEASE_NONE);
  }
  // Without a channel change, refusal is still terminal and releases
  // the live session exactly once. Never replay an unacknowledged call.
  for (unsigned op : {3u, 5u, 6u}) {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.refuseAt = op;
    runMock(d, core);
    assert(d.sends == op + 1 && d.attaches == 1 && d.releases == 1 && !d.staleSends);
    assert(core.status.stage < 0 && core.status.release == SSR_RELEASE_DONE && !core.expected_ctx);
  }

  // 6b. kSinkFd discard sink strictly for .../registry/DIR (refuses non-DIR writes)
  {
    MockDsp d;
    SsrCore core;
    d.packBytes = mini;
    d.testSink = true;
    runMock(d, core);
    assert(d.next2s == 9);
    assert(core.status.refused == 3);
    assert(core.status.opens == 1);
    printf("kSinkFd DIR probe OK (refused non-DIR=%u)\n", core.status.refused);
  }

  // 7. Verify real generated pack outside git if present
  const char *home = getenv("HOME");
  if (home) {
    char pbuf[512];
    snprintf(pbuf, sizeof(pbuf), "%s/muyu-inputs/android-z63/muyu-sensors.pack", home);
    FILE *fp = fopen(pbuf, "rb");
    if (fp) {
      fseek(fp, 0, SEEK_END);
      long sz = ftell(fp);
      fseek(fp, 0, SEEK_SET);
      assert(sz > SSP_HEADER && sz <= (long)SL_MAX_BYTES);
      std::vector<uint8_t> real((size_t)sz);
      assert(fread(real.data(), 1, (size_t)sz, fp) == (size_t)sz);
      fclose(fp);
      SspHeader rh = {};
      SspPack rpk = {};
      assert(ssp_header(real.data(), (uint32_t)real.size(), &rh) == 0);
      assert(rh.total == (uint64_t)real.size());
      assert(ssp_open(&rpk, &rh, real.data() + SSP_HEADER) == 0);
      uint32_t bits = sl_contents(&rpk);
      assert(bits == (SL_HAS_REG_CONFIG | SL_HAS_JSON_LIST | SL_HAS_REGISTRY | SL_HAS_SOC0));
      assert(ssp_find(&rpk, "/.muyu/library_path") >= 0);
      printf("Real pack OK: %u entries, %zu bytes, bits=0x%x\n", rpk.count, real.size(), bits);
    }
  }

  printf("sensors_rpc_host: ALL CHECKS PASSED\n");
  return 0;
}
