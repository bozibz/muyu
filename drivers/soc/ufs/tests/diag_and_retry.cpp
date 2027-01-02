// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan multi-threaded tests for:
//   1. UfsRootDiagnostics / UfsSlotDiagnostic 31-slot thread safety (RootDiagnostics.h)
//   2. Non-blocking delayed retry queue for async store completions (UfsRetryQueue.h)
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "../RootDiagnostics.h"
#include "../UfsRetryQueue.h"

namespace {

struct FakeRetryItem {
  unsigned id = 0;
  uint64_t retryAt = 0;
  FakeRetryItem *nextRetry = nullptr;
};

void testDiagnostics31SlotThreadSafety ()
{
  constexpr unsigned kNumSlots = 31;
  constexpr unsigned kOpsPerSlot = 2000;
  UfsRootDiagnostics root;
  UfsSlotDiagnostic slots[kNumSlots];

  std::vector<std::thread> workers;
  workers.reserve (kNumSlots + 1);
  for (unsigned s = 0; s < kNumSlots; ++s) {
    workers.emplace_back ([&, s] () {
      for (unsigned i = 0; i < kOpsPerSlot; ++i) {
        ufsDiagInc (root.command);
        slots[s].lba = uint64_t (s) * 100000ULL + i;
        slots[s].type = 1;
        slots[s].opcode = (i & 1) ? 0x2a : 0x28;
        slots[s].lun = 0;
        slots[s].ocs = (i % 100 == 0) ? 3U : 0U;
        slots[s].scsi = (i % 100 == 0) ? 0x08U : 0U;
        slots[s].residual = i & 7;
        slots[s].sense = 0x020400U;
        slots[s].result = (i % 100 == 0) ? 0xe00002d6U : 0U;
        if (i % 100 == 0) ufsDiagPublishSlot (root, slots[s]);
      }
    });
  }

  std::atomic<bool> done { false };
  unsigned snapshots = 0;
  char text[2500];
  std::thread reader ([&] () {
    while (!done.load (std::memory_order_acquire)) {
      UfsRootDiagnostics snap;
      ufsDiagSnapshot (snap, root);
      const int n = formatUfsRootDiagnostics (text, sizeof (text), snap, "stress snapshot");
      assert (n > 0);
      ++snapshots;
    }
  });

  for (auto &t : workers) t.join ();
  done.store (true, std::memory_order_release);
  reader.join ();

  assert (ufsDiagLoad (root.command) == kNumSlots * kOpsPerSlot);
  assert (snapshots > 0);
}

void testDelayedRetryQueueAndBackoff ()
{
  assert (ufsRetryDelayUs (0) == 50);
  assert (ufsRetryDelayUs (1) == 100);
  assert (ufsRetryDelayUs (2) == 200);
  assert (ufsRetryDelayUs (3) == 400);
  assert (ufsRetryDelayUs (4) == 1000);
  assert (ufsRetryDelayUs (49) == 1000);

  assert (ufsStatusRetryable (1, 0x08, 0));
  assert (ufsStatusRetryable (1, 0x28, 49));
  assert (!ufsStatusRetryable (1, 0x08, 50));
  assert (!ufsStatusRetryable (1, 0x02, 0));
  assert (!ufsStatusRetryable (0, 0x08, 0));

  UfsDelayedRetryQueue<FakeRetryItem> q;
  FakeRetryItem a { 1 }, b { 2 }, c { 3 };
  uint64_t arm = 0;
  assert (q.pushLocked (&a, 500, &arm) && arm == 500);
  assert (!q.pushLocked (&b, 700, &arm));  // later than armed 500
  assert (q.pushLocked (&c, 200, &arm) && arm == 200);  // earlier -> re-arm

  bool rearm = false;
  uint64_t nextArm = 0;
  FakeRetryItem *due = q.popDueLocked (199, &rearm, &nextArm);
  assert (!due && rearm && nextArm == 200);

  due = q.popDueLocked (500, &rearm, &nextArm);
  assert (due && rearm && nextArm == 700);
  unsigned seenMask = 0;
  while (due) {
    seenMask |= 1U << due->id;
    due = due->nextRetry;
  }
  assert (seenMask == ((1U << 1) | (1U << 3)));

  due = q.popDueLocked (700, &rearm, &nextArm);
  assert (due && due->id == 2 && !due->nextRetry && !rearm && nextArm == 0);
  assert (q.empty ());
}

}  // namespace

int main ()
{
  testDiagnostics31SlotThreadSafety ();
  testDelayedRetryQueueAndBackoff ();
  std::puts ("ufs-diag-and-retry: all tests passed");
  return 0;
}
