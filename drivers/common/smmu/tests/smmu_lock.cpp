// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for Sm8750SmmuLock.h:
//   1. Uncontended acquire/release succeeds with CAS tag verification
//   2. Wrong-tag release does NOT clobber the real holder's lock
//   3. Contended acquire spins briefly (~200 us) then yields via IOSleep(1) instead of busy-waiting 2.5 s
//   4. Sm8750AppsSmmuGuard releases with its own tag
#include <cassert>
#include <cstdint>
#include <cstdio>

static uint64_t gDelayCalls = 0;
static uint64_t gDelayUs = 0;
static uint64_t gSleepCalls = 0;
static uint64_t gSleepMs = 0;
static uint32_t gReleaseAtSleep = 0;

extern "C" {
volatile uint32_t sm8750_apps_smmu_owner = 0;
volatile uint32_t sm8750_gcc_vote_owner = 0;
}

inline void IODelay(uint32_t us) {
  ++gDelayCalls;
  gDelayUs += us;
}

inline void IOSleep(uint32_t ms) {
  ++gSleepCalls;
  gSleepMs += ms;
  if (gReleaseAtSleep && gSleepCalls >= gReleaseAtSleep) {
    __atomic_store_n(&sm8750_apps_smmu_owner, 0u, __ATOMIC_RELEASE);
  }
}

#include "../Sm8750SmmuLock.h"

int main() {
  // 1. Tag 0 rejected; basic acquire & wrong-tag release rejected.
  assert(!sm8750AppsSmmuAcquire(0));
  assert(sm8750AppsSmmuAcquire(0x1111u));
  assert(!sm8750AppsSmmuRelease(0));
  assert(!sm8750AppsSmmuRelease(0x2222u));
  assert(sm8750_apps_smmu_owner == 0x1111u);
  assert(sm8750AppsSmmuRelease(0x1111u));
  assert(sm8750_apps_smmu_owner == 0u);

  // 2. Contended acquire uses bounded spin then IOSleep(1) backoff.
  sm8750_apps_smmu_owner = 0xAAAAu;
  gDelayCalls = gDelayUs = gSleepCalls = gSleepMs = 0;
  gReleaseAtSleep = 3;
  assert(sm8750AppsSmmuAcquire(0xBBBBu));
  assert(sm8750_apps_smmu_owner == 0xBBBBu);
  assert(gDelayUs <= 200u);
  assert(gSleepCalls == 3u && gSleepMs == 3u);
  assert(sm8750AppsSmmuRelease(0xBBBBu));
  assert(sm8750_apps_smmu_owner == 0u);

  // 3. Timeout returns false without burning full CPU.
  sm8750_apps_smmu_owner = 0xCCCCu;
  gDelayCalls = gDelayUs = gSleepCalls = gSleepMs = 0;
  gReleaseAtSleep = 0;
  assert(!sm8750AppsSmmuAcquire(0xDDDDu, 5u, 1000u)); // 5 ms budget
  assert(gDelayUs <= 200u);
  assert(gSleepCalls >= 4u);
  assert(sm8750_apps_smmu_owner == 0xCCCCu);
  assert(sm8750AppsSmmuRelease(0xCCCCu));

  // 4. Guard releases with its own tag (never clobbers another owner if stolen).
  {
    Sm8750AppsSmmuGuard guard(0x1234u);
    assert(guard.held);
    assert(sm8750_apps_smmu_owner == 0x1234u);
  }
  assert(sm8750_apps_smmu_owner == 0u);

  {
    Sm8750AppsSmmuGuard guard(0x1234u);
    assert(guard.held);
    sm8750_apps_smmu_owner = 0x5678u;
  }
  assert(sm8750_apps_smmu_owner == 0x5678u);
  sm8750AppsSmmuRelease();
  assert(sm8750_apps_smmu_owner == 0u);

  std::printf("smmu-lock: all tests passed\n");
  return 0;
}
