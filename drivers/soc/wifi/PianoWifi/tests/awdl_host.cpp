// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AwdlContract.h"
#include <cassert>

using namespace awdl_contract;

static Contract running() {
  Contract c;
  assert(c.create() == Result::Ok);
  assert(c.configure() == Result::Ok);
  assert(c.start() == Result::Ok);
  return c;
}

int main() {
  {
    Contract c;
    assert(c.start() == Result::BadState);
    assert(c.create() == Result::Ok);
    assert(c.configure() == Result::Ok);
    assert(c.start() == Result::Ok);
    assert(c.requestRole(Role::Client) == Result::Ok);
    assert(c.roleGranted(false) == Result::Unsupported);
    assert(c.roleState() == RoleState::Idle);
    assert(c.requestRole(Role::Master) == Result::Ok);
    assert(c.roleTimeout() == Result::Unsupported);
    assert(c.roleState() == RoleState::Idle);
  }
  {
    Contract c = running();
    assert(c.requestRole(Role::Client) == Result::Ok);
    assert(c.roleGranted(true) == Result::Ok);
    assert(c.activateRole(false) == Result::NotAssociated);
    assert(c.activateRole(true) == Result::Ok);
    FrameMeta f{FrameClass::PublicAction, LengthBucket::UpTo128};
    assert(c.enqueue(f, 1000) == Result::NotAssociated);
    c.setInfrastructureState(true, false, false);
    for (int i = 0; i < Contract::kQueueCapacity; ++i) assert(c.enqueue(f, 1000) == Result::Ok);
    assert(c.enqueue(f, 1000) == Result::RateLimited);
    FrameMeta out{};
    assert(c.dequeue(&out) == Result::Ok);
    assert(c.enqueue(f, 1100) == Result::Ok);
    c.setBluetoothHighPriority(true);
    assert(c.dequeue(&out) == Result::BluetoothPriority);
    c.setBluetoothHighPriority(false);
    assert(c.dequeue(&out) == Result::Ok);
    assert(out.kind == FrameClass::PublicAction && out.length == LengthBucket::UpTo128);
    c.setInfrastructureState(true, true, false);
    assert(c.enqueue(f, 1200) == Result::Busy);
    c.setInfrastructureState(true, false, true);
    assert(c.enqueue(f, 1200) == Result::Busy);
    assert(c.stop() == Result::Ok);
    assert(c.lifecycle() == Lifecycle::Configured && c.queued() == 0);
    assert(c.remove() == Result::Ok);
  }
  {
    Contract c = running();
    assert(c.requestRole(Role::Client) == Result::Ok);
    assert(c.roleGranted(true) == Result::Ok);
    assert(c.activateRole(true) == Result::Ok);
    c.setInfrastructureState(true, false, false);
    FrameMeta f{};
    for (int i = 0; i < Contract::kQueueCapacity; ++i) assert(c.enqueue(f, 0) == Result::Ok);
    assert(c.enqueue(f, 0) == Result::RateLimited);
    assert(c.counters().rateLimited == 1);
  }
  // PR #26 (Ath12kWifi 40fce60): off-channel switch only when hasTxData is true while STA is busy.
  {
    StaCoexState bulk{true, 5180u, true, true, true};
    assert(awdlOffchanRocGapMs(bulk, 5745u, /*escalated=*/true, /*peerCount=*/2,
                               /*hasPendingTx=*/true, /*hasTxData=*/false, /*discoveryBoost=*/false) == kStaBulkRocGapMs);
    assert(awdlOffchanRocGapMs(bulk, 5745u, /*escalated=*/false, /*peerCount=*/2,
                               /*hasPendingTx=*/false, /*hasTxData=*/false, /*discoveryBoost=*/true) == kStaStreamRocGapMs);
    assert(awdlOffchanRocGapMs(bulk, 5745u, /*escalated=*/false, /*peerCount=*/2,
                               /*hasPendingTx=*/true, /*hasTxData=*/true, /*discoveryBoost=*/false) == kStaStreamXferGapMs);
    assert(!awdlShouldSwitchOffchan(bulk, 5745u, false, false));
    assert(!awdlShouldSwitchOffchan(bulk, 5745u, false, true));
    assert(awdlShouldSwitchOffchan(bulk, 5745u, true, false));

    StaCoexState stream{true, 5180u, true, true, false};
    assert(awdlOffchanRocGapMs(stream, 5745u, true, 1, true, false, false) == kStaStreamRocGapMs);
    assert(awdlOffchanRocGapMs(stream, 5745u, true, 1, true, true, false) == kStaStreamXferGapMs);
    assert(!awdlShouldSwitchOffchan(stream, 5745u, false, false));
    assert(awdlShouldSwitchOffchan(stream, 5745u, false, true));
    assert(awdlShouldSwitchOffchan(stream, 5745u, true, false));

    StaCoexState active{true, 5180u, true, false, false};
    assert(awdlOffchanRocGapMs(active, 5745u, true, 1, true, false, false) == kStaQuietRocGapMs);
    assert(awdlOffchanRocGapMs(active, 5745u, false, 1, true, true, false) == kStaStreamXferGapMs);
    assert(awdlOffchanRocGapMs(active, 5745u, true, 1, false, false, true) == kStaEscalatedGapMs);

    // Same home channel always returns 0 gap and allows immediately.
    assert(awdlOffchanRocGapMs(bulk, 5180u, false, 0, false, false, false) == 0u);
    assert(!awdlShouldSwitchOffchan(bulk, 5180u, true, true));

    RocBackoffState roc;
    // Disabled opt-in always defers.
    assert(!roc.allowRocCoex(false, bulk, 5745u, true, 2, true, true, true, 1000));
    // Idle action / escalated / pending non-data under bulk STA must NOT switch channel.
    assert(!roc.allowRocCoex(true, bulk, 5745u, true, 2, true, false, false, 1000));
    assert(roc.nextAllowedMs == 1000u + kStaBulkRocGapMs);
    // Real AWDL data TX switches immediately once the gap elapses.
    assert(!roc.allowRocCoex(true, bulk, 5745u, false, 2, true, true, false, 1050));
    assert(roc.allowRocCoex(true, bulk, 5745u, false, 2, true, true, false, 1000u + kStaBulkRocGapMs));
    assert(roc.nextAllowedMs == 1000u + kStaBulkRocGapMs + kStaStreamXferGapMs);
    // Home channel stays permitted regardless of backoff.
    assert(roc.allowRocCoex(true, bulk, 5180u, false, 0, false, false, false, 1000u + kStaBulkRocGapMs + 1u));
  }
}
