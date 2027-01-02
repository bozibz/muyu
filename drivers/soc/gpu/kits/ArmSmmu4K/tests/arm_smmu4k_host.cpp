// SPDX-License-Identifier: MIT
// Adversarial host unit tests for ArmSmmu4K P0 + P1 optimizations:
//   - Default 4 KiB backward compatibility (bit 52 off & rejected by default audit)
//   - ARMv8 Contiguous Bit (bit 52 / 64 KiB) build/audit/live + negative cases
//   - 4x4K (16 KiB) group alignment, atomic release PTE stores, child-before-link,
//     Break-Before-Make partial unmap, failure injection & poison/retention contract
//   - TLBIVAL batch limit (512 -> 2048), optional 64 KiB contiguous stride & benchmark
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <vector>

#include "ArmSmmu4K.h"
#include "ArmSmmu4KAudit.h"
#include "ArmSmmu4KContext.h"
#include "ArmSmmu4KLive.h"
#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"
#include "ArmSmmu4KTableMemory.h"

static int gFailures = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      ++gFailures;                                                               \
    }                                                                            \
  } while (0)

static constexpr uint64_t kPage = 4096;
static constexpr uint64_t kPaBase = 0x80000000ull;
static constexpr uint32_t kId0 = 1u << 30;                                 // S1TS
static constexpr uint32_t kId1 = (1u << 28) | 4u;                          // 4 pages (16 KiB stride=4K), 4 banks
static constexpr uint32_t kId2 = (1u << 12) | (5u << 8) | (5u << 4);       // 4K, 48b VA, 48b PA
static constexpr size_t kCbOff = 4u * 4096u;                               // pages=4, bank=0

// ---------- Simple contiguous-pool table IO for ArmSmmu4KBuild / Audit ----------
struct PoolReadCtx {
  const uint64_t *mem;
  uint64_t base_pa;
  size_t pages;
};
static int pool_read_desc(void *cookie, uint64_t pa, uint64_t *out) {
  auto *c = static_cast<PoolReadCtx *>(cookie);
  if ((pa & 7u) || pa < c->base_pa || pa - c->base_pa >= c->pages * kPage) return -1;
  *out = c->mem[(pa - c->base_pa) / 8];
  return 0;
}

// ---------- Page-allocating table provider for ArmSmmu4KLive ----------
struct PagePool {
  struct Entry {
    uint64_t pa;
    std::vector<uint64_t> data;
    Entry(uint64_t p) : pa(p), data(512, 0) {}
  };
  std::vector<Entry *> entries;
  uint64_t next_pa = 0x90000000ull;
  size_t max_pages = 64;
  bool fail_alloc = false;

  ~PagePool() {
    for (Entry *e : entries) delete e;
  }
  uint64_t *raw(uint64_t pa) const {
    for (Entry *e : entries)
      if (e->pa == pa) return e->data.data();
    return nullptr;
  }
  static int alloc_cb(void *cookie, uint64_t *pa, volatile uint64_t **map) {
    auto *p = static_cast<PagePool *>(cookie);
    if (p->fail_alloc || p->entries.size() >= p->max_pages) return -1;
    auto *e = new Entry(p->next_pa);
    p->next_pa += kPage;
    p->entries.push_back(e);
    *pa = e->pa;
    *map = e->data.data();
    return 0;
  }
  static volatile uint64_t *find_cb(void *cookie, uint64_t pa) {
    auto *p = static_cast<PagePool *>(cookie);
    return p->raw(pa);
  }
  static int overlaps_cb(void *cookie, uint64_t pa, uint64_t bytes) {
    auto *p = static_cast<PagePool *>(cookie);
    for (Entry *e : p->entries) {
      if (pa < e->pa + kPage && e->pa < pa + bytes) return 1;
    }
    return 0;
  }
  ArmSmmu4KTablePages provider() { return {this, alloc_cb, find_cb, overlaps_cb}; }
};

// ---------- Mock MMIO for ArmSmmu4KProgram / ArmSmmu4KLive ----------
struct MmIoEvent {
  char kind;  // 'W' = write32, 'Q' = write64, 'P' = publish
  size_t off;
  uint64_t val;
};
struct MockSmmuIo {
  std::map<size_t, uint32_t> regs32;
  std::map<size_t, uint64_t> regs64;
  std::vector<MmIoEvent> events;
  unsigned tlbi_all = 0, tlbi_asid = 0, tlbi_val = 0, tlb_sync = 0, barriers = 0;
  bool force_timeout = false;
  uint64_t last_tlbi_val = 0;
  std::vector<uint64_t> tlbi_vals;

  MockSmmuIo() {
    regs32[0x20] = kId0;
    regs32[0x24] = kId1;
    regs32[0x28] = kId2;
  }
  void resetCounts() {
    tlbi_all = tlbi_asid = tlbi_val = tlb_sync = barriers = 0;
    events.clear();
    tlbi_vals.clear();
  }
  void install(const ArmSmmu4KContextImage &img) {
    regs32[0x1000] = img.cbar;
    regs32[0x1800] = img.cba2r;
    regs32[kCbOff + 0x00] = img.sctlr;
    regs32[kCbOff + 0x10] = img.tcr2;
    regs64[kCbOff + 0x20] = img.ttbr0;
    regs64[kCbOff + 0x28] = img.ttbr1;
    regs32[kCbOff + 0x30] = img.tcr;
    regs32[kCbOff + 0x38] = img.mair0;
    regs32[kCbOff + 0x3c] = img.mair1;
    regs32[kCbOff + 0x58] = 0;
    regs32[kCbOff + 0x7f4] = 0;
  }
  static int rd32(void *c, size_t off, uint32_t *out) {
    auto *m = static_cast<MockSmmuIo *>(c);
    if (off == kCbOff + 0x7f4 && m->force_timeout) {
      *out = 1;
      return 0;
    }
    auto it = m->regs32.find(off);
    *out = it == m->regs32.end() ? 0 : it->second;
    return 0;
  }
  static int rd64(void *c, size_t off, uint64_t *out) {
    auto *m = static_cast<MockSmmuIo *>(c);
    auto it = m->regs64.find(off);
    *out = it == m->regs64.end() ? 0 : it->second;
    return 0;
  }
  static int wr32(void *c, size_t off, uint32_t v) {
    auto *m = static_cast<MockSmmuIo *>(c);
    m->events.push_back({'W', off, v});
    if (off == kCbOff + 0x618) {
      ++m->tlbi_all;
      return 0;
    }
    if (off == kCbOff + 0x610) {
      ++m->tlbi_asid;
      return 0;
    }
    if (off == kCbOff + 0x7f0) {
      ++m->tlb_sync;
      return 0;
    }
    m->regs32[off] = v;
    return 0;
  }
  static int wr64(void *c, size_t off, uint64_t v) {
    auto *m = static_cast<MockSmmuIo *>(c);
    m->events.push_back({'Q', off, v});
    if (off == kCbOff + 0x620) {
      ++m->tlbi_val;
      m->last_tlbi_val = v;
      m->tlbi_vals.push_back(v);
      return 0;
    }
    m->regs64[off] = v;
    return 0;
  }
  static int barrier(void *c) {
    ++static_cast<MockSmmuIo *>(c)->barriers;
    return 0;
  }
  ArmSmmu4KIo io() { return {this, 0x10000, rd32, rd64, wr32, wr64, barrier}; }
};

struct PubCtx {
  unsigned calls = 0;
  unsigned fail_on = 0;  // 1-based call index to fail
  std::vector<volatile uint64_t *> seen_pages;
  std::vector<std::vector<uint64_t>> snapshots;
  PagePool *pool = nullptr;
  MockSmmuIo *io = nullptr;
  uint64_t root_pa = 0;
  bool check_concurrent = false;
  bool bad_concurrent = false;
  unsigned saw_all_zero_block_at_publish = 0;
  unsigned saw_plain4k_survivors_at_publish = 0;

  void reset() {
    calls = 0;
    fail_on = 0;
    seen_pages.clear();
    snapshots.clear();
    bad_concurrent = false;
    saw_all_zero_block_at_publish = 0;
    saw_plain4k_survivors_at_publish = 0;
  }
  static int publish(void *cookie, volatile uint64_t *page, size_t bytes) {
    auto *p = static_cast<PubCtx *>(cookie);
    ++p->calls;
    if (bytes != kPage) {
      p->bad_concurrent = true;
      return -1;
    }
    std::vector<uint64_t> snap(512, 0);
    for (size_t i = 0; i < 512; ++i) snap[i] = page[i];
    p->seen_pages.push_back(page);
    p->snapshots.push_back(snap);
    if (p->io) p->io->events.push_back({'P', size_t(p->calls), uint64_t(reinterpret_cast<uintptr_t>(page))});
    if (p->check_concurrent && p->pool) {
      // Every non-zero leaf descriptor encountered must be 4K-aligned valid PTE;
      // never a mixed contiguous block (partial bit 52 within a 16-entry group).
      const uint64_t *root = p->pool->raw(p->root_pa);
      if (page != root) {
        bool is_leaf = false;
        for (size_t i = 0; i < 512; ++i) {
          if (snap[i] && (snap[i] & 0xffc0000000000000ull)) is_leaf = true;
        }
        if (is_leaf) {
          for (size_t g = 0; g < 512; g += 16) {
            unsigned cset = 0;
            for (size_t m = 0; m < 16; ++m) {
              uint64_t d = snap[g + m];
              if (!d) continue;
              if ((d & 3u) != 3u) p->bad_concurrent = true;
              if (d & ARM_SMMU_4K_PTE_CONTIGUOUS) ++cset;
            }
            if (cset != 0 && cset != 16) p->bad_concurrent = true;
          }
        }
      }
      // Track contiguous block 0x10000 (slot 16..31) transitions during BBM partial unmap
      if (p->pool->entries.size() >= 3 && page == p->pool->entries.back()->data.data()) {
        unsigned valid = 0, cset = 0;
        for (size_t m = 16; m < 32; ++m) {
          if (snap[m]) ++valid;
          if (snap[m] & ARM_SMMU_4K_PTE_CONTIGUOUS) ++cset;
        }
        if (valid == 0) ++p->saw_all_zero_block_at_publish;
        if (valid == 12 && cset == 0) ++p->saw_plain4k_survivors_at_publish;
      }
    }
    if (p->fail_on && p->calls == p->fail_on) return -1;
    return 0;
  }
};

static uint64_t *walk_l3(uint64_t *tables, const ArmSmmu4KConfig &cfg, const ArmSmmu4KResult &res, uint64_t va) {
  size_t table = 0;
  for (unsigned level = res.start_level; level < 3; ++level) {
    unsigned shift = 39 - 9 * level;
    unsigned width = level == res.start_level ? cfg.input_bits - shift : 9;
    size_t slot = table * 512 + ((va >> shift) & ((1u << width) - 1));
    uint64_t d = tables[slot];
    if ((d & 3u) != 3u) return nullptr;
    table = size_t(((d & 0x0000fffffffff000ull) - cfg.table_physical) / kPage);
  }
  return tables + table * 512;
}

static void testBuildAndAuditDefault4K() {
  std::vector<uint64_t> tables(16 * 512, 0);
  ArmSmmu4KConfig cfg{39, 40, kPaBase, 4096};
  ArmSmmu4KRange r{0x10000, 0x81000000, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  ArmSmmu4KResult res{};
  CHECK(ArmSmmu4KBuild(&cfg, &r, 1, tables.data(), 16, &res) == ArmSmmu4KSuccess);
  uint64_t *l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  CHECK(l3 != nullptr);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);

  std::vector<unsigned char> visited(16, 0);
  PoolReadCtx rctx{tables.data(), kPaBase, 16};
  ArmSmmu4KTableIo tio{&rctx, pool_read_desc};
  ArmSmmu4KAuditRegion ar{&r, 1, 16, 65536, visited.data(), visited.size()};
  ArmSmmu4KTableAuditResult ares{};
  CHECK(ArmSmmu4KAuditTables(&tio, &cfg, &res, &ar, res.root_physical, &ares) == ArmSmmu4KSuccess);
  CHECK(ares.complete == 1 && ares.leaf_pages == 16);

  // Inject bit 52 -> default strict 4K audit must reject with StateMismatch.
  l3[16] |= ARM_SMMU_4K_PTE_CONTIGUOUS;
  CHECK(ArmSmmu4KAuditTables(&tio, &cfg, &res, &ar, res.root_physical, &ares) == ArmSmmu4KStateMismatch);
  CHECK(ares.iova == 0x10000);
}

static void testBuildAndAuditContiguousBit52() {
  std::vector<uint64_t> tables(16 * 512, 0);
  std::vector<unsigned char> visited(16, 0);
  ArmSmmu4KConfig cfg{39, 40, kPaBase, 4096};
  ArmSmmu4KResult res{};
  PoolReadCtx rctx{tables.data(), kPaBase, 16};
  ArmSmmu4KTableIo tio{&rctx, pool_read_desc};
  ArmSmmu4KTableAuditResult ares{};

  // Invalid flag refused.
  ArmSmmu4KRange single{0x10000, 0x81000000, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, &single, 1, tables.data(), 16, 0x80u, &res) == ArmSmmu4KArgument);

  // 1) 16 contiguous 4K pages (single 64K range) -> all 16 set bit 52.
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, &single, 1, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  uint64_t *l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  CHECK(l3 != nullptr);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0);
  ArmSmmu4KAuditRegion ar{&single, 1, 16, 65536, visited.data(), visited.size()};
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &ar, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KSuccess);
  CHECK(ares.complete == 1 && ares.leaf_pages == 16);
  // Default audit (flags=0) must reject bit 52.
  CHECK(ArmSmmu4KAuditTables(&tio, &cfg, &res, &ar, res.root_physical, &ares) == ArmSmmu4KStateMismatch);

  // Negative audit: clear bit 52 on 1 subpage -> StateMismatch at that exact IOVA.
  l3[23] &= ~ARM_SMMU_4K_PTE_CONTIGUOUS;
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &ar, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KStateMismatch);
  CHECK(ares.iova == 0x17000);
  l3[23] |= ARM_SMMU_4K_PTE_CONTIGUOUS;
  // Negative audit: mutate AP (bit 7 = RO) on 1 subpage -> StateMismatch.
  l3[19] |= (1u << 7);
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &ar, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KStateMismatch);
  CHECK(ares.iova == 0x13000);
  l3[19] &= ~(UINT64_C(1) << 7);
  // Negative audit: mutate AttrIndx (bit 2 = WB) on 1 subpage -> StateMismatch.
  l3[20] |= (UINT64_C(1) << 2);
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &ar, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KStateMismatch);
  CHECK(ares.iova == 0x14000);
  l3[20] &= ~(UINT64_C(1) << 2);

  // 2) 4 adjacent 16 KiB CPU pages (contiguous PA, 64K aligned, same attrs) -> all 16 set bit 52.
  ArmSmmu4KRange four16k[4];
  for (unsigned k = 0; k < 4; ++k)
    four16k[k] = {0x10000 + k * 0x4000ull, 0x81000000 + k * 0x4000ull, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, four16k, 4, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0);
  ArmSmmu4KAuditRegion ar4{four16k, 4, 16, 65536, visited.data(), visited.size()};
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &ar4, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KSuccess);

  // 3) Unaligned 128 KiB range [0x04000, 0x24000): only middle 64K block [0x10000..0x20000) sets bit 52.
  ArmSmmu4KRange unalign{0x04000, 0x81004000, 0x20000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, &unalign, 1, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, 0x04000);
  for (unsigned i = 4; i < 16; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0);
  for (unsigned i = 32; i < 36; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);
  ArmSmmu4KAuditRegion aru{&unalign, 1, 16, 65536, visited.data(), visited.size()};
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &aru, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KSuccess);

  // 4) Negative eligibility cases: 15 pages, PA gap, unaligned PA, attribute mismatch.
  ArmSmmu4KRange fifteen{0x10000, 0x81000000, 15 * kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, &fifteen, 1, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  for (unsigned i = 16; i < 31; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);
  // Inject bit 52 on ineligible 15-page group -> Audit must reject.
  l3[16] |= ARM_SMMU_4K_PTE_CONTIGUOUS;
  ArmSmmu4KAuditRegion ar15{&fifteen, 1, 16, 65536, visited.data(), visited.size()};
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &ar15, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KStateMismatch);

  ArmSmmu4KRange paGap[2] = {
      {0x10000, 0x81000000, 7 * kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2},
      {0x17000, 0x81008000, 9 * kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2},
  };
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, paGap, 2, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);

  ArmSmmu4KRange unalignPa{0x10000, 0x81001000, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, &unalignPa, 1, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);

  ArmSmmu4KRange attrDiff[2] = {
      {0x10000, 0x81000000, 15 * kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2},
      {0x1f000, 0x8100f000, 1 * kPage, ArmSmmu4KRead, 0, 2},  // RO != RW
  };
  CHECK(ArmSmmu4KBuildWithFlags(&cfg, attrDiff, 2, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, 0x10000);
  for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);
  ArmSmmu4KAuditRegion arAttr{attrDiff, 2, 16, 65536, visited.data(), visited.size()};
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &arAttr, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KSuccess);

  // 5) Upper region (TTBR1) including top-most 64 KiB block ending at 0xffffffffffffffff.
  ArmSmmu4KRange top{0xffffffffffff0000ull, 0x82000000, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
  CHECK(ArmSmmu4KBuildUpperWithFlags(&cfg, &top, 1, tables.data(), 16, ArmSmmu4KBuildFlagContiguous, &res) == ArmSmmu4KSuccess);
  l3 = walk_l3(tables.data(), cfg, res, top.iova);
  CHECK(l3 != nullptr);
  for (unsigned i = 496; i < 512; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0);
  ArmSmmu4KAuditRegion arTop{&top, 1, 16, 65536, visited.data(), visited.size()};
  CHECK(ArmSmmu4KAuditTablesWithFlags(&tio, &cfg, &res, &arTop, res.root_physical, ArmSmmu4KBuildFlagContiguous, &ares) == ArmSmmu4KSuccess);
}

static void setupLiveContext(PagePool &pool, ArmSmmu4KTablePages &tp, ArmSmmu4KLiveArena &arena,
                             ArmSmmu4KLiveState &state, ArmSmmu4KContextConfig &ctx, MockSmmuIo &mio,
                             uint64_t bytes = 0x20000000ull) {
  tp = pool.provider();
  uint64_t root_pa = 0;
  volatile uint64_t *root_map = nullptr;
  CHECK(tp.allocate(tp.cookie, &root_pa, &root_map) == 0);
  arena = {{39, 40, root_pa, 262144}, 0, bytes, 0, &tp, nullptr, 0};
  state = {};
  CHECK(ArmSmmu4KLivePrepare(&arena, &state) == ArmSmmu4KSuccess);
  ctx = {};
  ctx.lower = &arena.config;
  ctx.lower_tables = &state.tables;
  ctx.id0 = kId0;
  ctx.id2 = kId2;
  ctx.asid = 7;
  ctx.coherent_walk = 0;
  ctx.stall_on_fault = 0;
  ctx.continue_after_fault = 1;
  ArmSmmu4KContextImage img{};
  CHECK(ArmSmmu4KEncodeContext(&ctx, &img) == ArmSmmu4KSuccess);
  mio.install(img);
}

static void testLiveGroup16KContiguousBbmAndPoison() {
  // --- A) Group16K + Contiguous map + Partial unmap BBM + Multi-range split + Audit ---
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo mio;
    setupLiveContext(pool, tp, arena, state, ctx, mio);
    PubCtx pub{};
    pub.pool = &pool;
    pub.io = &mio;
    pub.root_pa = arena.config.table_physical;
    pub.check_concurrent = true;
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    const unsigned flags = ArmSmmu4KLiveFlagContiguous | ArmSmmu4KLiveFlagGroup16K;

    // Group16K rejects non-16K aligned IOVA, PA, or bytes before allocating anything.
    size_t pages_before = pool.entries.size();
    ArmSmmu4KRange badIova{0x11000, 0x81000000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    ArmSmmu4KRange badPa{0x10000, 0x81001000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    ArmSmmu4KRange badSz{0x10000, 0x81000000, 0x3000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &badIova, 1, 1, 64, flags, &lres) == ArmSmmu4KBadRange);
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &badPa, 1, 1, 64, flags, &lres) == ArmSmmu4KBadRange);
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &badSz, 1, 1, 64, flags, &lres) == ArmSmmu4KBadRange);
    CHECK(pool.entries.size() == pages_before && !state.poisoned && lres.must_retain_resources == 1);

    // Map 4x16K contiguous pages (64 KiB block [0x10000, 0x20000)) in one batch -> all 16 set bit 52!
    ArmSmmu4KRange four16k[4];
    for (unsigned k = 0; k < 4; ++k)
      four16k[k] = {0x10000 + k * 0x4000ull, 0x81000000 + k * 0x4000ull, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, four16k, 4, 1, 64, flags, &lres) == ArmSmmu4KSuccess);
    CHECK(lres.complete == 1 && lres.must_retain_resources == 0 && !pub.bad_concurrent);
    // Child L3 table must have been all-zero when first published (before L2->L3 link).
    CHECK(pub.snapshots.size() >= 3);
    for (size_t i = 0; i < 512; ++i) CHECK(pub.snapshots[0][i] == 0);
    // L3 descriptors for 0x10000..0x1f000 all have bit 52 set.
    uint64_t *l3 = pool.entries.back()->data.data();
    for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0);

    // LiveAuditFlags and default strict audit check.
    lr.ranges = four16k;
    lr.count = 4;
    CHECK(ArmSmmu4KLiveAuditFlags(&arena, &state, four16k, 4, flags, &lres) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KLiveAudit(&arena, &state, four16k, 4, &lres) == ArmSmmu4KStateMismatch);

    // Partial unmap of 1x16K page ([0x14000, 0x18000)) triggers BBM:
    //   zero all 16 -> publish -> TLBIVAL all 16 + 1 TLBSYNC -> restore 12 with bit 52 = 0 -> publish!
    mio.resetCounts();
    pub.reset();
    pub.check_concurrent = true;
    ArmSmmu4KRange hole = four16k[1];
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &hole, 1, 0, 64, flags, &lres) == ArmSmmu4KSuccess);
    CHECK(lres.complete == 1 && lres.translation_removed == 1 && !pub.bad_concurrent);
    CHECK(pub.saw_all_zero_block_at_publish == 1);
    CHECK(pub.saw_plain4k_survivors_at_publish == 1);
    CHECK(mio.tlbi_val == 16 && mio.tlbi_asid == 0 && mio.tlb_sync == 1);
    // Confirm event order: Publish(zero) -> TLBIVAL*16 -> TLBSYNC -> Publish(restore plain 4K)
    CHECK(mio.events.front().kind == 'P' && mio.events.back().kind == 'P');
    for (unsigned i = 16; i < 20; ++i) CHECK(l3[i] != 0 && (l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);
    for (unsigned i = 20; i < 24; ++i) CHECK(l3[i] == 0);
    for (unsigned i = 24; i < 32; ++i) CHECK(l3[i] != 0 && (l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0);

    ArmSmmu4KRange remain3[3] = {four16k[0], four16k[2], four16k[3]};
    lr.ranges = remain3;
    lr.count = 3;
    CHECK(ArmSmmu4KLiveAuditFlags(&arena, &state, remain3, 3, flags, &lres) == ArmSmmu4KSuccess);
    // Remaining 12 are plain 4K (no bit 52), so default 4K audit now passes too!
    CHECK(ArmSmmu4KLiveAudit(&arena, &state, remain3, 3, &lres) == ArmSmmu4KSuccess);

    // Unmap the remaining 3x16K pages.
    mio.resetCounts();
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, remain3, 3, 0, 64, flags, &lres) == ArmSmmu4KSuccess);
    CHECK(mio.tlbi_val == 12 && mio.tlb_sync == 1);
    for (unsigned i = 16; i < 32; ++i) CHECK(l3[i] == 0);

    // Multi-range split inside a fresh contiguous 64K block: unmap [0x10000,0x14000) & [0x18000,0x1c000).
    lr.ranges = nullptr;
    lr.count = 0;
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, four16k, 4, 1, 64, flags, &lres) == ArmSmmu4KSuccess);
    for (unsigned i = 16; i < 32; ++i) CHECK((l3[i] & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0);
    lr.ranges = four16k;
    lr.count = 4;
    mio.resetCounts();
    ArmSmmu4KRange twoHoles[2] = {four16k[0], four16k[2]};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, twoHoles, 2, 0, 64, flags, &lres) == ArmSmmu4KSuccess);
    CHECK(mio.tlbi_val == 16 && mio.tlb_sync == 1);  // zero duplicate TLBIVALs!
    ArmSmmu4KRange surv2[2] = {four16k[1], four16k[3]};
    CHECK(ArmSmmu4KLiveAuditFlags(&arena, &state, surv2, 2, flags, &lres) == ArmSmmu4KSuccess);
  }

  // --- B) Failure injection: publish fail on child table -> parent NOT linked, poisoned=1 ---
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo mio;
    setupLiveContext(pool, tp, arena, state, ctx, mio);
    PubCtx pub{};
    pub.fail_on = 1;  // fail publishing the first newly allocated child table
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    ArmSmmu4KRange r{0x10000, 0x81000000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &r, 1, 1, 64, ArmSmmu4KLiveFlagGroup16K, &lres) == ArmSmmu4KIoError);
    CHECK(state.poisoned == 1 && lres.complete == 0 && lres.must_retain_resources == 1);
    CHECK(state.tables.table_pages == 1);  // child was NOT counted or linked
    const uint64_t *root = pool.raw(arena.config.table_physical);
    for (size_t i = 0; i < 512; ++i) CHECK(root[i] == 0);
    // Subsequent operations refuse poisoned state.
    CHECK(ArmSmmu4KLiveAudit(&arena, &state, nullptr, 0, &lres) == ArmSmmu4KArgument);
  }

  // --- C) Failure injection: allocate() fails -> ArmSmmu4KCapacity, NOT poisoned, audit clean ---
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo mio;
    setupLiveContext(pool, tp, arena, state, ctx, mio);
    pool.fail_alloc = true;
    PubCtx pub{};
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    ArmSmmu4KRange r{0x10000, 0x81000000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &r, 1, 1, 64, ArmSmmu4KLiveFlagGroup16K, &lres) == ArmSmmu4KCapacity);
    CHECK(state.poisoned == 0 && lres.complete == 0 && lres.must_retain_resources == 1);
    CHECK(ArmSmmu4KLiveAudit(&arena, &state, nullptr, 0, &lres) == ArmSmmu4KSuccess);
  }

  // --- D) Failure injection: publish fails on 2nd leaf page (cross-2MiB) -> poisoned=1 ---
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo mio;
    setupLiveContext(pool, tp, arena, state, ctx, mio);
    PubCtx pub{};
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    // First map a tiny anchor to finish generation 0 cleanly.
    ArmSmmu4KRange anchor{0x00000, 0x81000000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &anchor, 1, 1, 64, ArmSmmu4KLiveFlagGroup16K, &lres) == ArmSmmu4KSuccess);
    lr.ranges = &anchor;
    lr.count = 1;
    // Map two ranges across L3 boundary (0x1fc000 in L3[0] and 0x200000 in L3[1]); fail on 2nd leaf publish.
    ArmSmmu4KRange cross[2] = {
        {0x1fc000, 0x81100000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2},
        {0x200000, 0x81200000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2},
    };
    // First publish during this call: L3[1] child(1), parent L2(2), leaf L3[0](3), leaf L3[1](4 -> fail!).
    pub.reset();
    pub.fail_on = 4;
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, cross, 2, 1, 64, ArmSmmu4KLiveFlagGroup16K, &lres) == ArmSmmu4KIoError);
    CHECK(state.poisoned == 1 && lres.complete == 0 && lres.must_retain_resources == 1);
  }

  // --- E) Failure injection: TLBSYNC timeout on unmap & Phase-2 publish fail on BBM ---
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo mio;
    setupLiveContext(pool, tp, arena, state, ctx, mio);
    PubCtx pub{};
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    ArmSmmu4KRange blk{0x10000, 0x81000000, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &blk, 1, 1, 64, ArmSmmu4KLiveFlagContiguous, &lres) == ArmSmmu4KSuccess);
    lr.ranges = &blk;
    lr.count = 1;
    // Fail Phase 2 publish during partial unmap (Phase 1 = call 1, Phase 2 = call 2).
    pub.reset();
    pub.fail_on = 2;
    ArmSmmu4KRange sub{0x14000, 0x81004000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &sub, 1, 0, 64, ArmSmmu4KLiveFlagContiguous, &lres) == ArmSmmu4KIoError);
    CHECK(state.poisoned == 1 && lres.complete == 0 && lres.translation_removed == 0 && lres.must_retain_resources == 1);
  }
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo mio;
    setupLiveContext(pool, tp, arena, state, ctx, mio);
    PubCtx pub{};
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    ArmSmmu4KRange blk{0x10000, 0x81000000, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &blk, 1, 1, 64, ArmSmmu4KLiveFlagContiguous, &lres) == ArmSmmu4KSuccess);
    lr.ranges = &blk;
    lr.count = 1;
    mio.force_timeout = true;
    CHECK(ArmSmmu4KLiveUpdateContextBatchFlags(&io, 0, &ctx, &lr, nullptr, 0, &vis, &blk, 1, 0, 8, ArmSmmu4KLiveFlagContiguous, &lres) == ArmSmmu4KTimeout);
    CHECK(state.poisoned == 1 && lres.complete == 0 && lres.translation_removed == 0 && lres.must_retain_resources == 1);
  }

  // --- F) Dual-region cross-poison ---
  {
    PagePool loPool, hiPool;
    ArmSmmu4KTablePages loTp = loPool.provider(), hiTp = hiPool.provider();
    uint64_t loRoot = 0, hiRoot = 0;
    volatile uint64_t *loMap = nullptr, *hiMap = nullptr;
    CHECK(loTp.allocate(loTp.cookie, &loRoot, &loMap) == 0);
    hiPool.next_pa = 0x92000000ull;
    CHECK(hiTp.allocate(hiTp.cookie, &hiRoot, &hiMap) == 0);
    ArmSmmu4KLiveArena loArena{{39, 40, loRoot, 65536}, 0, 0x10000000ull, 0, &loTp, nullptr, 0};
    ArmSmmu4KLiveArena hiArena{{39, 40, hiRoot, 65536}, 0xffffff8000000000ull, 0x10000000ull, 1, &hiTp, nullptr, 0};
    ArmSmmu4KLiveState loState{}, hiState{};
    CHECK(ArmSmmu4KLivePrepare(&loArena, &loState) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KLivePrepare(&hiArena, &hiState) == ArmSmmu4KSuccess);
    ArmSmmu4KContextConfig ctx{};
    ctx.lower = &loArena.config;
    ctx.lower_tables = &loState.tables;
    ctx.upper = &hiArena.config;
    ctx.upper_tables = &hiState.tables;
    ctx.id0 = kId0;
    ctx.id2 = kId2;
    ctx.asid = 9;
    ArmSmmu4KContextImage img{};
    CHECK(ArmSmmu4KEncodeContext(&ctx, &img) == ArmSmmu4KSuccess);
    MockSmmuIo mio;
    mio.install(img);
    PubCtx pub{};
    pub.fail_on = 1;
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo io = mio.io();
    ArmSmmu4KLiveRegion lo{&loArena, &loState, nullptr, 0}, hi{&hiArena, &hiState, nullptr, 0};
    ArmSmmu4KLiveResult lres{};
    ArmSmmu4KRange r{0x10000, 0x81000000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatch(&io, 0, &ctx, &lo, &hi, 0, &vis, &r, 1, 1, 64, &lres) == ArmSmmu4KIoError);
    CHECK(loState.poisoned == 1 && hiState.poisoned == 1 && lres.must_retain_resources == 1);
  }
}

static void testTlbBatchLimitStrideAndBenchmark() {
  CHECK(ArmSmmu4KTlbPageLimitLegacy == 512);
  CHECK(ArmSmmu4KTlbPageLimit == 2048);

  MockSmmuIo mio;
  ArmSmmu4KIo io = mio.io();
  ArmSmmu4KProgramResult pr{};

  // Exact limit 2048 pages (8 MiB) succeeds with 2048 TLBIVAL writes and 1 TLBSYNC.
  ArmSmmu4KRange r8m{0x100000, 0, 2048ull * kPage, 0, 0, 0};
  mio.resetCounts();
  CHECK(ArmSmmu4KSyncContextTlbPages(&io, kCbOff, 7, &r8m, 1, 64, &pr) == ArmSmmu4KSuccess);
  CHECK(mio.tlbi_val == 2048 && mio.tlbi_asid == 0 && mio.tlb_sync == 1);
  CHECK(mio.tlbi_vals.front() == ((0x100000ull >> 12) | (7ull << 48)));
  CHECK(mio.tlbi_vals.back() == (((0x100000ull + 2047ull * kPage) >> 12) | (7ull << 48)));

  // 2049 pages refused by SyncContextTlbPages.
  ArmSmmu4KRange rOver{0x100000, 0, 2049ull * kPage, 0, 0, 0};
  CHECK(ArmSmmu4KSyncContextTlbPages(&io, kCbOff, 7, &rOver, 1, 64, &pr) == ArmSmmu4KArgument);

  // Stride 65536 (opt-in contiguous) reduces TLBIVAL writes by 16x; 2 MiB stride reduces by 512x; invalid strides rejected.
  mio.resetCounts();
  CHECK(ArmSmmu4KSyncContextTlbPagesWithStride(&io, kCbOff, 7, &r8m, 1, ArmSmmu4KContiguousBytes, 64, &pr) == ArmSmmu4KSuccess);
  CHECK(mio.tlbi_val == 128 && mio.tlb_sync == 1);
  ArmSmmu4KRange r8m2m{0x200000, 0, 4ull * 0x200000u, 0, 0, 0};
  mio.resetCounts();
  CHECK(ArmSmmu4KSyncContextTlbPagesWithStride(&io, kCbOff, 7, &r8m2m, 1, 0x200000u, 64, &pr) == ArmSmmu4KSuccess);
  CHECK(mio.tlbi_val == 4 && mio.tlbi_asid == 0 && mio.tlb_sync == 1);
  CHECK(ArmSmmu4KSyncContextTlbPagesWithStride(&io, kCbOff, 7, &r8m, 1, 16384, 64, &pr) == ArmSmmu4KArgument);
  ArmSmmu4KRange rUnaligned64k{0x104000, 0, 0x10000, 0, 0, 0};
  CHECK(ArmSmmu4KSyncContextTlbPagesWithStride(&io, kCbOff, 7, &rUnaligned64k, 1, ArmSmmu4KContiguousBytes, 64, &pr) == ArmSmmu4KArgument);

  // Live unmap threshold switching: 1024 pages (4 MiB) -> TLBIVAL; 2049 pages (>8 MiB) -> TLBIASID.
  {
    PagePool pool;
    ArmSmmu4KTablePages tp{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    MockSmmuIo lmio;
    setupLiveContext(pool, tp, arena, state, ctx, lmio, 0x20000000ull);
    PubCtx pub{};
    ArmSmmu4KLiveVisibility vis{&pub, PubCtx::publish};
    ArmSmmu4KIo lio = lmio.io();
    ArmSmmu4KLiveRegion lr{&arena, &state, nullptr, 0};
    ArmSmmu4KLiveResult lres{};

    // Anchor to move past generation 0 (observed path uses TLBIASID).
    ArmSmmu4KRange anchor{0x0, 0x80000000, 0x4000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    CHECK(ArmSmmu4KLiveUpdateContextBatch(&lio, 0, &ctx, &lr, nullptr, 0, &vis, &anchor, 1, 1, 64, &lres) == ArmSmmu4KSuccess);

    // 4 MiB unmap -> TLBIVAL (1024 writes, 0 TLBIASID, 1 TLBSYNC).
    ArmSmmu4KRange r4m{0x100000, 0x81000000, 1024ull * kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    ArmSmmu4KRange before2[2] = {anchor, r4m};
    lr.ranges = &anchor;
    lr.count = 1;
    CHECK(ArmSmmu4KLiveUpdateContextBatch(&lio, 0, &ctx, &lr, nullptr, 0, &vis, &r4m, 1, 1, 64, &lres) == ArmSmmu4KSuccess);
    lmio.resetCounts();
    lr.ranges = before2;
    lr.count = 2;
    CHECK(ArmSmmu4KLiveUpdateContextBatch(&lio, 0, &ctx, &lr, nullptr, 0, &vis, &r4m, 1, 0, 64, &lres) == ArmSmmu4KSuccess);
    CHECK(lmio.tlbi_val == 1024 && lmio.tlbi_asid == 0 && lmio.tlb_sync == 1);

    // 2049-page (>8 MiB) unmap -> TLBIASID fallback (0 TLBIVAL, 1 TLBIASID, 1 TLBSYNC).
    ArmSmmu4KRange rBig{0x100000, 0x81000000, 2049ull * kPage, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    ArmSmmu4KRange beforeBig[2] = {anchor, rBig};
    lr.ranges = &anchor;
    lr.count = 1;
    CHECK(ArmSmmu4KLiveUpdateContextBatch(&lio, 0, &ctx, &lr, nullptr, 0, &vis, &rBig, 1, 1, 64, &lres) == ArmSmmu4KSuccess);
    lmio.resetCounts();
    lr.ranges = beforeBig;
    lr.count = 2;
    CHECK(ArmSmmu4KLiveUpdateContextBatch(&lio, 0, &ctx, &lr, nullptr, 0, &vis, &rBig, 1, 0, 64, &lres) == ArmSmmu4KSuccess);
    CHECK(lmio.tlbi_val == 0 && lmio.tlbi_asid == 1 && lmio.tlb_sync == 1);
  }

  // Host benchmark summary: compare legacy limit 512 vs new limit 2048 vs opt-in 64K contiguous stride.
  printf("\n[ArmSmmu4K TLB invalidation benchmark]\n");
  printf("  %-10s  %-20s  %-20s  %-20s\n", "Size", "Legacy(512,4K)", "New(2048,4K)", "Contig(2048,64K)");
  for (unsigned pages : {16u, 128u, 512u, 1024u, 2048u, 4096u}) {
    const unsigned kb = pages * 4;
    const unsigned leg_val = pages <= ArmSmmu4KTlbPageLimitLegacy ? pages : 0;
    const unsigned leg_asid = pages <= ArmSmmu4KTlbPageLimitLegacy ? 0 : 1;
    const unsigned new_val = pages <= ArmSmmu4KTlbPageLimit ? pages : 0;
    const unsigned new_asid = pages <= ArmSmmu4KTlbPageLimit ? 0 : 1;
    const unsigned csteps = pages / 16;
    const unsigned c_val = csteps <= ArmSmmu4KTlbPageLimit ? csteps : 0;
    const unsigned c_asid = csteps <= ArmSmmu4KTlbPageLimit ? 0 : 1;
    ArmSmmu4KRange br{0x100000, 0, uint64_t(pages) * kPage, 0, 0, 0};
    mio.resetCounts();
    if (new_val) CHECK(ArmSmmu4KSyncContextTlbPages(&io, kCbOff, 7, &br, 1, 64, &pr) == ArmSmmu4KSuccess);
    else CHECK(ArmSmmu4KSyncContextTlb(&io, kCbOff, 7, 0, 64, &pr) == ArmSmmu4KSuccess);
    CHECK(mio.tlbi_val == new_val && mio.tlbi_asid == new_asid && mio.tlb_sync == 1);
    mio.resetCounts();
    CHECK(ArmSmmu4KSyncContextTlbPagesWithStride(&io, kCbOff, 7, &br, 1, ArmSmmu4KContiguousBytes, 64, &pr) == ArmSmmu4KSuccess);
    CHECK(mio.tlbi_val == c_val && mio.tlbi_asid == c_asid && mio.tlb_sync == 1);
    printf("  %5u KiB  %4u VAL / %u ASID     %4u VAL / %u ASID     %4u VAL / %u ASID\n",
           kb, leg_val, leg_asid, new_val, new_asid, c_val, c_asid);
  }
}

static void testPaged2mBlockUnmapTlbivalAndAudit() {
  struct PagedPool {
    enum : size_t { kMaxPages = 128 };
    enum : uint64_t { kBasePa = 0x40000000ull };
    alignas(4096) uint64_t mem[kMaxPages][512]{};
    bool used[kMaxPages]{};
    size_t live = 0;

    static int alloc(void *c, uint64_t *pa, volatile uint64_t **cpu) {
      auto *p = static_cast<PagedPool *>(c);
      for (size_t i = 0; i < kMaxPages; ++i) {
        if (!p->used[i]) {
          p->used[i] = true;
          ++p->live;
          *pa = kBasePa + i * kPage;
          *cpu = p->mem[i];
          return 0;
        }
      }
      return 1;
    }
    static void rel(void *c, uint64_t pa, volatile uint64_t *) {
      auto *p = static_cast<PagedPool *>(c);
      const size_t idx = (pa - kBasePa) / kPage;
      CHECK(idx < kMaxPages && p->used[idx]);
      p->used[idx] = false;
      --p->live;
    }
    static volatile uint64_t *cpuOf(void *c, uint64_t pa) {
      auto *p = static_cast<PagedPool *>(c);
      if (pa < kBasePa || ((pa - kBasePa) & (kPage - 1))) return nullptr;
      const size_t idx = (pa - kBasePa) / kPage;
      return idx < kMaxPages ? p->mem[idx] : nullptr;
    }
    static int pub(void *, volatile uint64_t *, size_t) { return 0; }
    static int owns(void *, uint64_t pa, uint64_t bytes) {
      const uint64_t end = kBasePa + kMaxPages * kPage;
      return (pa < end && pa + bytes > kBasePa) ? 1 : 0;
    }
  };
  struct LinearRun {
    uint64_t pa;
    uint64_t len;
    static int run(void *c, uint64_t off, uint64_t *p, uint64_t *b) {
      auto *r = static_cast<const LinearRun *>(c);
      if (off >= r->len) return 1;
      *p = r->pa + off;
      *b = r->len - off;
      return 0;
    }
  };
  struct BbmCtx {
    MockSmmuIo *mio;
    ArmSmmu4KIo io;
    uint32_t syncs = 0;
    static int sync(void *c, uint64_t) {
      auto *b = static_cast<BbmCtx *>(c);
      ++b->syncs;
      ArmSmmu4KProgramResult pr{};
      return ArmSmmu4KSyncContextTlb(&b->io, kCbOff, 7u, 0, 64u, &pr) == ArmSmmu4KSuccess
                 ? ArmSmmu4KBbmSyncOk
                 : ArmSmmu4KBbmSyncError;
    }
  };

  PagedPool pool;
  ArmSmmu4KPagedSpace sp{};
  const ArmSmmu4KPagedConfig cfg{39u, 40u, 0x100000000ull, UINT64_C(1) << 39};
  const ArmSmmu4KPagedPages pages{&pool, PagedPool::alloc, PagedPool::rel, PagedPool::cpuOf, PagedPool::pub, PagedPool::owns};
  CHECK(ArmSmmu4KPagedInit(&sp, &cfg, &pages) == ArmSmmu4KSuccess);
  MockSmmuIo mio;
  BbmCtx bbm{&mio, mio.io(), 0u};
  ArmSmmu4KPagedSetBbmSync(&sp, BbmCtx::sync, &bbm);

  const ArmSmmu4KPagedAttrs wb{ArmSmmu4KRead | ArmSmmu4KWrite, ArmSmmu4KAttrWriteBack, 3u};

  // 1. Map 8 MiB (4 x 2 MiB contiguous aligned) -> 4 L2 blocks, 0 L3 tables allocated!
  const uint64_t iova8m = 0x100200000ull;
  const uint64_t bytes8m = 4ull * ARM_SMMU_4K_BLOCK_SIZE;
  LinearRun run8m{0x180000000ull, bytes8m};
  ArmSmmu4KPagedRuns runs8m{&run8m, LinearRun::run};
  ArmSmmu4KPagedReservation res{};
  const size_t worst = ArmSmmu4KPagedWorstCase(&sp, iova8m, bytes8m);
  CHECK(ArmSmmu4KPagedReserve(&sp, worst, &res) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedPlan plan{};
  CHECK(ArmSmmu4KPagedMap(&sp, &res, iova8m, bytes8m, &runs8m, &wb, &plan) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedCancel(&sp, &res);
  CHECK(sp.counters.blocks == 4u);
  CHECK(sp.counters.leaves == 4u * 512u);
  CHECK(sp.counters.level_pages[3] == 0u); // zero L3 tables needed!

  uint64_t desc = 0;
  CHECK(ArmSmmu4KPagedLookup(&sp, iova8m + 0x200000ull + 0x123000ull, &desc) == ArmSmmu4KSuccess);
  CHECK((desc & 3u) == 1u); // L2 block descriptor
  CHECK((desc & UINT64_C(0x0000fffffffff000)) == 0x180200000ull);

  ArmSmmu4KPagedRecord rec{iova8m, bytes8m, wb, &runs8m};
  ArmSmmu4KPagedAuditResult ar{};
  CHECK(ArmSmmu4KPagedAudit(&sp, &rec, 1, &ar) == ArmSmmu4KSuccess);
  CHECK(ar.blocks == 4u && ar.leaves == 4u * 512u);

  // 2. Unmap pure 8 MiB L2 blocks -> 2 MiB strided TLBIVAL (4 writes, 0 TLBIASID, 1 TLBSYNC).
  uint64_t retired[16]{};
  CHECK(ArmSmmu4KPagedUnmap(&sp, iova8m, bytes8m, &wb, nullptr, 0, &plan) == ArmSmmu4KSuccess);
  CHECK(plan.kind == ArmSmmu4KPagedTlbPages);
  CHECK(plan.tlb_stride == ARM_SMMU_4K_BLOCK_SIZE);
  CHECK(plan.leaves == 4u * 512u);
  CHECK(sp.counters.blocks == 0u && sp.counters.leaves == 0u);
  mio.resetCounts();
  ArmSmmu4KRange ur{iova8m, 0, bytes8m, ArmSmmu4KRead, 0, 2};
  ArmSmmu4KProgramResult pr{};
  CHECK(ArmSmmu4KSyncContextTlbPagesWithStride(&bbm.io, kCbOff, 7u, &ur, 1, plan.tlb_stride, 64u, &pr) == ArmSmmu4KSuccess);
  CHECK(mio.tlbi_val == 4u && mio.tlbi_asid == 0u && mio.tlb_sync == 1u);

  // 3. Map 5 MiB (2 x 2 MiB L2 blocks + 1 MiB L3 tail), then unmap cleanly with table retirement.
  const uint64_t bytes5m = 2ull * ARM_SMMU_4K_BLOCK_SIZE + (1ull << 20);
  LinearRun run5m{0x190000000ull, bytes5m};
  ArmSmmu4KPagedRuns runs5m{&run5m, LinearRun::run};
  CHECK(ArmSmmu4KPagedReserve(&sp, ArmSmmu4KPagedWorstCase(&sp, iova8m, bytes5m), &res) == ArmSmmu4KSuccess);
  CHECK(ArmSmmu4KPagedMap(&sp, &res, iova8m, bytes5m, &runs5m, &wb, &plan) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedCancel(&sp, &res);
  CHECK(sp.counters.blocks == 2u && sp.counters.level_pages[3] == 1u);
  ArmSmmu4KPagedRecord rec5{iova8m, bytes5m, wb, &runs5m};
  CHECK(ArmSmmu4KPagedAudit(&sp, &rec5, 1, &ar) == ArmSmmu4KSuccess);
  CHECK(ar.blocks == 2u);

  // Partial unmap of 64 KiB inside the first 2 MiB block -> BBM L2->L3 split!
  const uint32_t syncsBefore = bbm.syncs;
  CHECK(ArmSmmu4KPagedUnmap(&sp, iova8m + 0x10000ull, 0x10000ull, &wb, retired, 16, &plan) == ArmSmmu4KSuccess);
  CHECK(bbm.syncs == syncsBefore + 1u);
  CHECK(sp.counters.l2_splits == 1u && sp.counters.blocks == 1u && sp.counters.level_pages[3] == 2u);
  CHECK(plan.kind == ArmSmmu4KPagedTlbAsid && plan.walk == 1u);

  // Unmap remaining sub-ranges and retire all empty tables cleanly.
  CHECK(ArmSmmu4KPagedUnmap(&sp, iova8m, 0x10000ull, &wb, retired, 16, &plan) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedRelease(&sp, retired, plan.retired);
  CHECK(ArmSmmu4KPagedUnmap(&sp, iova8m + 0x20000ull, bytes5m - 0x20000ull, &wb, retired, 16, &plan) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedRelease(&sp, retired, plan.retired);
  CHECK(sp.counters.blocks == 0u && sp.counters.leaves == 0u);
  CHECK(ArmSmmu4KPagedTrim(&sp, retired, 16, &plan) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedRelease(&sp, retired, plan.retired);
  CHECK(sp.counters.retired_pending == 0u);
  CHECK(ArmSmmu4KPagedAudit(&sp, nullptr, 0, &ar) == ArmSmmu4KSuccess);

  // 4. Verify 64K CONTIGUOUS L3 leaves keep strict 4 KiB TLBIVAL stride (64K bit-52 TLBI stays disabled!).
  LinearRun run64k{0x1a0000000ull, 0x10000ull};
  ArmSmmu4KPagedRuns runs64k{&run64k, LinearRun::run};
  CHECK(ArmSmmu4KPagedReserve(&sp, ArmSmmu4KPagedWorstCase(&sp, iova8m, 0x10000ull), &res) == ArmSmmu4KSuccess);
  CHECK(ArmSmmu4KPagedMap(&sp, &res, iova8m, 0x10000ull, &runs64k, &wb, &plan) == ArmSmmu4KSuccess);
  ArmSmmu4KPagedCancel(&sp, &res);
  CHECK(ArmSmmu4KPagedUnmap(&sp, iova8m, 0x10000ull, &wb, nullptr, 0, &plan) == ArmSmmu4KSuccess);
  CHECK(plan.kind == ArmSmmu4KPagedTlbPages && plan.tlb_stride == kPage);

  // 5. Teardown leaves zero leaked table pages!
  CHECK(ArmSmmu4KPagedTeardown(&sp) == ArmSmmu4KSuccess);
  CHECK(pool.live == 0u);
}

int main() {
  testBuildAndAuditDefault4K();
  testBuildAndAuditContiguousBit52();
  testLiveGroup16KContiguousBbmAndPoison();
  testTlbBatchLimitStrideAndBenchmark();
  testPaged2mBlockUnmapTlbivalAndAudit();
  if (gFailures) {
    fprintf(stderr, "FAILED: %d check(s)\n", gFailures);
    return 1;
  }
  printf("ALL ARM_SMMU_4K HOST TESTS PASSED!\n");
  return 0;
}
