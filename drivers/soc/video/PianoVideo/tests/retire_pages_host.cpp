// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <vector>
#include "VideoArena.h"
#include "VideoDirect.h"

using namespace pianovideo;

namespace {
struct MockBank {
  struct Log { void note(const char *, ...) {} } hw;
  unsigned writes = 0, polls = 0;
  bool complete = false;
  void wr(uint64_t pa, uint32_t, const char *)
  {
    assert(pa == kSmmu + ((writes & 1u) ? vsmmu::kTlbSync : vsmmu::kTlbiAll));
    ++writes;
  }
  bool poll(uint64_t pa, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *last)
  {
    assert(pa == kSmmu + vsmmu::kTlbStatus);
    *last = complete ? 0 : 1;
    ++polls;
    return complete;
  }
};

void failedAdmissions()
{
  constexpr unsigned count = vsmmu::kMaxSessionTablePages;
  std::vector<uint64_t> words(count * 512u), uc(vsmmu::kUcPages);
  vsmmu::Tables t{words.data(), 0x8e0000000ull, count, nullptr};
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x8d0000000ull + i * 4096ull;
  assert(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e8000000ull));
  unsigned next = vsmmu::kTablePages;
  session::Layout a, b;
  assert(a.init() && a.setBase(session::kArenaBase, session::kArenaBytes));
  assert(b.init() && b.setBase(session::kArenaBase + session::kArenaBytes, session::kArenaBytes));
  std::vector<uint64_t> pages(a.arenaPages), other(b.arenaPages);
  for (unsigned i = 0; i < pages.size(); ++i) {
    pages[i] = 0x900000000ull + i * 4096ull;
    other[i] = 0x920000000ull + i * 4096ull;
  }
  assert(session::mapArenaSlice(t, next, b, other.data()));
  const uint32_t first = a.buf[0].iova(), neighbor = b.buf[0].iova();
  const auto sentinel = vsmmu::walk(t, neighbor);
  assert(sentinel != 0);
  for (unsigned mode = 0; mode < 6; ++mode) {
    unsigned syncs = 0, attaches = 0;
    auto publish = [&] {
      ++syncs;
      assert(bool(vsmmu::walk(t, first)) == (syncs == 1));
      assert(vsmmu::walk(t, neighbor) == sentinel);
      return syncs == 1 ? mode != 1 && mode != 2 : mode != 2 && mode != 4;
    };
    auto attach = [&] { ++attaches; return mode == 5; };
    const auto oldNext = next;
    auto result = session::admitArenaSlice(t, next, a, mode ? pages.data() : nullptr, publish, attach);
    assert(syncs == (mode == 0 ? 0u : mode == 5 ? 1u : 2u));
    assert(attaches == unsigned(mode >= 3));
    assert(result.needsDetach == (mode == 2 || mode == 4));
    assert(result.result == (mode == 5 ? kOk : mode == 3 ? kErrNoMemory : kErrSmmu));
    if (!mode) assert(next == oldNext);
    assert(bool(vsmmu::walk(t, first)) == (mode == 5));
    assert(vsmmu::walk(t, neighbor) == sentinel);
  }
}
} // namespace

int main()
{
  failedAdmissions();
  const unsigned total = vsmmu::kTablePages + vsmmu::kZcTablePages;
  std::vector<uint64_t> storage(total * 512u), uc(vsmmu::kUcPages);
  vsmmu::Tables t{storage.data(), 0x08e0000000ull, total, nullptr};
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x08d0000000ull + i * 4096ull;
  assert(vsmmu::build(t, uc.data(), vsmmu::kUcPages, 0x08e1000000ull));
  const uint32_t base = vsmmu::zcSlotIova(2);
  unsigned next = vsmmu::kTablePages;
  constexpr unsigned n = 6120;
  std::vector<uint64_t> pages(n);
  for (unsigned i = 0; i < n; ++i) pages[i] = 0x08c2000000ull + i * 4096ull;
  assert(vsmmu::rewriteL3Leaves(t, next, base, pages.data(), n));
  assert(vsmmu::walk(t, base) == pages.front());
  assert(vsmmu::walk(t, base + (n - 1u) * 4096u) == pages.back());

  MockBank bank;
  unsigned cleaned = 0;
  auto clean = [&](const void *, uint64_t len) { assert(len == 4096u); ++cleaned; };
  auto sync = [&] { assert(cleaned >= 3); return vsmmu::tlbSync(bank, 0); };
  direct::UnmapBatch batch;
  assert(batch.canRelease(sync) && !bank.polls);
  batch.record(vsmmu::restoreL3Leaves(t, base, n, nullptr), t, base, n, clean);
  assert(!vsmmu::walk(t, base) && !vsmmu::walk(t, base + (n - 1u) * 4096u));
  assert(!batch.canRelease(sync) && bank.polls == 1); // TLB busy, cannot free
  bank.complete = true;
  assert(batch.canRelease(sync) && bank.polls == 2);
  direct::UnmapBatch partial;
  partial.record(false, t, base, n, clean);
  partial.record(true, t, base, n, clean);
  assert(!partial.canRelease(sync) && bank.polls == 3 && bank.writes == 6);
  std::puts("retire_pages_host: 6120 P010 pages, busy TLB, retry and partial detach passed");
}
