// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#include "PianoVideoVTSurface.h"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace pianovideo::vtsurface;

// The independently decoded 27.3 contract: lookup installs two references;
// invalidate removes the handle, release removes the buffer, stop revokes the
// creator task. This models that contract, not hardware or IOKit qualification.
struct Peer {
  bool creator=true, handle=false, buffer=false;
  uint32_t liveID=0, fail=0;
  std::vector<uint32_t> calls;
  bool lookup(uint32_t id) {
    if (!creator || handle || buffer) return false;
    liveID=id; handle=buffer=true; return true;
  }
  int call(uint32_t selector,uint32_t id) {
    calls.push_back(selector);
    assert(id==liveID);
    if (selector==fail) return -1;
    if (selector==Invalidate) { assert(handle); handle=false; }
    else { assert(selector==Release && buffer); buffer=false; }
    return 0;
  }
  void close() { creator=handle=buffer=false; }
};
int main() {
  Peer old;
  assert(old.lookup(30)); old.close(); assert(!old.lookup(30));
  Peer p; Lease lease;
  assert(!lease.acquire(0));
  for (unsigned frame=0;frame<120;++frame) {
    // Repeated IDs and fresh IDs; the client never stops between pictures.
    const uint32_t id=frame<60?30:frame;
    assert(p.lookup(id) && lease.acquire(id));
    assert(!lease.acquire(id+1)); // at most one output reference pair
    // Identical disposal on success, invalid layout, copy failure or cancel.
    assert(lease.dispose(p) && !lease.held() && !p.handle && !p.buffer);
    assert(p.creator);
    const auto calls=p.calls.size(); assert(lease.dispose(p));
    assert(p.calls.size()==calls); // no duplicate decrement
  }
  assert(p.calls.size()==240);
  for (unsigned i=0;i<240;i+=2)
    assert(p.calls[i]==Invalidate && p.calls[i+1]==Release);
  for (const uint32_t failure : {Invalidate,Release}) {
    Peer bad; Lease pending; bad.fail=failure;
    assert(bad.lookup(30) && pending.acquire(30));
    assert(!pending.dispose(bad));
    assert(bad.calls.size()==2); // second obligation survives first failure
    assert(pending.held() && !pending.acquire(31));
    assert(pending.handle==(failure==Invalidate));
    assert(pending.buffer==(failure==Release));
    bad.close(); pending.closed(); assert(!pending.held());
  }
  p.close(); lease.closed();
  // zcSpare protection: spare ZC slots cannot be evicted by stale-ID or LRU, reject duplicate pushes,
  // clear zcSpare on pop, and clear cleanly on ZC fallback / closeAll.
  {
    LruCache<2> cache;
    cache.ensureRootOpen();
    auto unmapOk = [](unsigned) { return true; };
    auto notBusy = [](unsigned) { return false; };
    const int s0 = cache.insert(10, 0x100, 0x200, 4096, -1, unmapOk, notBusy);
    assert(s0 == 0);
    cache.markZcMapped(0);
    assert(cache.pushZcSpare(0));
    assert(!cache.pushZcSpare(0)); // duplicate push rejected
    // Stale-ID eviction must NOT evict slot 0 while zcSpare is true.
    cache.evictStaleId(10, -1, unmapOk);
    assert(cache.slots[0].occupied && cache.slots[0].zcSpare && cache.acct.staleEvicts == 0);
    // Insert fills slot 1; subsequent LRU eviction skips spare slot 0 and evicts slot 1.
    const int s1 = cache.insert(20, 0x101, 0x201, 4096, -1, unmapOk, notBusy);
    assert(s1 == 1);
    const int s2 = cache.insert(30, 0x102, 0x202, 4096, -1, unmapOk, notBusy);
    assert(s2 == 1 && cache.slots[0].occupied && cache.slots[0].id == 10 && cache.slots[0].zcSpare);
    // Pop returns slot 0 and clears zcSpare; second pop returns -1.
    assert(cache.popZcSpare() == 0 && !cache.slots[0].zcSpare);
    assert(cache.popZcSpare() == -1);
    // clearAllZcSpare releases spare hold (ZC fallback path) so slot 0 becomes evictable again.
    assert(cache.pushZcSpare(0));
    cache.clearAllZcSpare();
    assert(!cache.slots[0].zcSpare && cache.popZcSpare() == -1);
    cache.closeAll(false, unmapOk);
    assert(cache.acct.balanced());
  }
  // DeviceLockState (erhai a75cb5c1): check lock return status, avoid unmatched unlock on failure,
  // idempotent lock/unlock, preserve kLockWrite vs kLockReadOnly options.
  {
    DeviceLockState dl;
    unsigned lockCalls = 0, unlockCalls = 0;
    uint32_t lastUnlockOpts = 0xdeadbeefu;
    assert(!dl.lock(false, kLockWrite, [&](uint32_t) { ++lockCalls; return 0; }));
    assert(lockCalls == 0u && !dl.locked);
    assert(!dl.lock(true, kLockWrite, [&](uint32_t) { ++lockCalls; return -1; }));
    assert(lockCalls == 1u && !dl.locked);
    dl.unlock([&](uint32_t o) { ++unlockCalls; lastUnlockOpts = o; });
    assert(unlockCalls == 0u);
    assert(dl.lock(true, kLockWrite, [&](uint32_t o) { ++lockCalls; assert(o == kLockWrite); return 0; }));
    assert(lockCalls == 2u && dl.locked && dl.options == kLockWrite);
    assert(dl.lock(true, kLockReadOnly, [&](uint32_t) { ++lockCalls; return 0; })); // already locked -> idempotent
    assert(lockCalls == 2u && dl.options == kLockWrite);
    dl.unlock([&](uint32_t o) { ++unlockCalls; lastUnlockOpts = o; });
    assert(unlockCalls == 1u && !dl.locked && lastUnlockOpts == kLockWrite);
    dl.unlock([&](uint32_t) { ++unlockCalls; }); // already unlocked -> idempotent
    assert(unlockCalls == 1u);
    assert(dl.lock(true, kLockReadOnly, [&](uint32_t o) { ++lockCalls; assert(o == kLockReadOnly); return 0; }));
    dl.unlock([&](uint32_t o) { ++unlockCalls; lastUnlockOpts = o; });
    assert(unlockCalls == 2u && lastUnlockOpts == kLockReadOnly);
  }
  puts("PianoVideo VT surface tests: repeated-ID/ref-pair/error/cancel/deviceLock bounds pass");
}
