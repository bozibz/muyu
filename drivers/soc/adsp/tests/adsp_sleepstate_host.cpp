// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AdspSleepState.h"
#include "CliffsDdrStats.h"
#include "CliffsVxMonitor.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using muyuadsp::AdspSleepState;

static void checkDdr()
{
  using Stats = muyuadsp::CliffsDdrStats;
  uint32_t mem[Stats::kWindow / 4] = {};
  auto &magic = mem[Stats::kOffset / 4];
  auto &count = mem[Stats::kOffset / 4 + 1];
  Stats s;
  unsigned sent = 0, reads = 0;
  bool changing = false;
  auto load = [&](uint32_t at) {
    assert(at >= 0xb8 && at < 0x1f0 + 23 * 4 && !(at & 3u));
    ++reads;
    if (changing && at == 0x1f0 + 22 * 4) return ++mem[at / 4];
    return mem[at / 4];
  };
  auto now = [] { return 500ull; };
  auto post = [&](const char *msg, uint32_t size) {
    assert(size == 64);
    ++sent;
    assert(!strcmp(msg, (sent & 1) ? "{class: ddr, action: freqsync}" : "{class: ddr, res: drvs_ddr_votes}"));
    return 0;
  };
  s.capture(post, load, now);
  assert(!s.valid && !sent);
  magic = 0xa1157a75;
  count = 20;
  s.capture(post, load, now);
  assert(!s.valid && !sent);
  count = 19;
  mem[0x1f0 / 4] = 0xdeadbeef;
  mem[0x1f0 / 4 + 22] = 42;
  s.capture(post, load, now);
  assert(s.valid && s.ticks == 500 && sent == 2 && s.words[78] == 0xdeadbeef && s.words[100] == 42);
  changing = true;
  reads = 0;
  s.capture(post, load, now);
  assert(!s.valid && sent == 4 && s.ticks == 0 && reads == 2 + 6 * Stats::kWords);
  for (unsigned fail : {1u, 2u}) {
    sent = reads = 0;
    s.capture([&](const char *, uint32_t) { return ++sent == fail ? -60 : 0; }, load, now);
    assert(!s.valid && sent == fail && reads == 2 && s.words[78] == 0);
  }
}

static void checkMonitor()
{
  for (bool rbsc : {false, true}) for (int fail : {0, 1, 2}) {
    muyuadsp::CliffsVxMonitor vx;
    vx.rbsc = rbsc;
    int sent = 0;
    auto send = [&](const char *msg, uint32_t bytes) {
      assert(bytes == 96);
      const char *start = rbsc ? "{class: lpm_mon, type: rbsc, dur: 1000, flush: 5, ts_adj: 1}"
                               : "{class: lpm_mon, type: cxpc, dur: 1000, flush: 5, ts_adj: 1}";
      assert(!strcmp(msg, ++sent % 2
                  ? start
                  : "{class: lpm_mon, type: cxpc, dur: 1000, flush: 1, log_once: 1}"));
      return sent == fail ? -60 : 0;
    };
    vx.transition(true, send);
    vx.transition(false, send);
    vx.enabled = true;
    vx.transition(false, send);
    assert(!sent);
    for (int round = 0; round < 2; ++round) {
      vx.transition(true, send);
      vx.transition(true, send);
      vx.transition(false, send);
      vx.transition(false, send);
    }
    assert(sent == (fail ? 2 : 4) && !vx.pending);
    assert(vx.requests == vx.restores && vx.errors == unsigned(fail != 0));
    assert(vx.enterRc == (fail == 1 ? -60 : 0) && vx.exitRc == (fail == 2 ? -60 : 0));
  }
}

int main()
{
  checkDdr();
  checkMonitor();
  constexpr uint32_t bytes = QCOM_SMP2P_ITEM_BYTES;
  uint32_t apps[bytes / 4] = {}, dsp[bytes / 4] = {}, copy[bytes / 4];
  QcomSmp2p link{}, peer{};
  AdspSleepState state;
  assert(!state.advertise(link, bytes));
  qcom_smp2p_init_out(&link, apps, 0, MUYU_ADSP_REMOTE_PID);
  qcom_smp2p_init_out(&peer, dsp, MUYU_ADSP_REMOTE_PID, 0);
  link.in = dsp;
  peer.in = apps;
  assert(!state.advertise(link, bytes));
  assert(qcom_smp2p_add_entry(&link, "master-kernel") == 0);
  assert(qcom_smp2p_add_entry(&peer, "sleepstate_see") == 0);
  assert(qcom_smp2p_update(&peer, 0, 1, 1));
  assert(!state.advertise(link, bytes - 4));
  assert(!state.advertise(peer, bytes));
  assert(state.advertise(link, bytes));
  assert(!state.advertise(link, bytes));
  AdspSleepState warm;
  assert(!warm.advertise(link, bytes));
  assert(qcom_smp2p_find_in(&peer, "sleepstate") == 1 && state.slot == 1);
  assert(qcom_smp2p_in_value(&peer, state.slot) == 0x1000u);
  // Preserve all 31 unrelated bits, the master entry and the peer's IRQ.
  qcom_smp2p_update(&link, 0, ~0u, 0x1234u);
  qcom_smp2p_update(&link, 1, ~0u, ~0u);
  memcpy(copy, apps, bytes);
  assert(!state.transition(link, false, true));
  assert(!state.transition(link, true, false));
  assert(state.errors == 1 && state.awake(link) && !state.pending);
  for (unsigned i = 1; i <= 1024; ++i) {
    assert(state.transition(link, true, true));
    assert(!state.awake(link) && state.pending);
    assert(qcom_smp2p_in_value(&peer, 1) == ~0x1000u);
    assert(!state.transition(link, true, true));
    // Restore even if the peer becomes unavailable or suspend aborts.
    assert(state.transition(link, false, i % 2));
    assert(!state.transition(link, false, true));
    assert(state.sleeps == i && state.wakes == i && state.errors == 1);
    assert(!state.pending && state.awake(link));
    assert(!memcmp(apps, copy, bytes) && qcom_smp2p_in_value(&link, 0) == 1);
  }
  // Do not touch a stale or reallocated slot.
  for (int word : {0, 1, 2, 3, 10}) {
    apps[word] ^= 1u;
    uint32_t corrupt[bytes / 4];
    memcpy(corrupt, apps, bytes);
    assert(!state.transition(link, true, true));
    assert(!memcmp(corrupt, apps, bytes));
    memcpy(apps, copy, bytes);
  }
  // A lost resume can be retried while ownership is still provable.
  assert(state.transition(link, true, true));
  apps[0] = 0;
  assert(!state.transition(link, false, true) && state.pending);
  apps[0] = QCOM_SMP2P_MAGIC;
  assert(state.transition(link, false, false) && state.awake(link));
  qcom_smp2p_update(&link, 1, 0x1000, 0);
  assert(!state.transition(link, true, true) && state.pending);
  assert(state.transition(link, false, false) && state.awake(link));
  puts("ADSP sleepstate: 1024 paired transitions, abort, missing peer and stale slot checks passed");
}
