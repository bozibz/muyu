// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for AdrenoHfiStartup read-only stage-1 diagnostics and poison lock.
#include "AdrenoHfi.h"
#include "AdrenoHfiStartup.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

static int gFails = 0;
#define CHECK(expr)                                                           \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);    \
      ++gFails;                                                               \
    }                                                                         \
  } while (0)

namespace {

struct AlignedShared {
  std::vector<uint8_t> backing;
  volatile uint32_t *ptr = nullptr;
  AlignedShared() : backing(16384 + 4096, 0) {
    uintptr_t raw = reinterpret_cast<uintptr_t>(backing.data());
    uintptr_t aligned = (raw + 4095u) & ~uintptr_t(4095u);
    ptr = reinterpret_cast<volatile uint32_t *>(aligned);
  }
};

struct MockHfiEnv {
  AlignedShared mem;
  uint64_t clock_us = 1000;
  uint64_t stall_jump_us = 0;  // if nonzero, wait_once advances clock by this amount
  bool auto_ack = false;
  bool deferred_ack = false;  // write ACK during first wait_once to simulate preempt after GMU replied
  uint32_t pending_hdr = 0;
  unsigned notifies = 0;

  static void writeAck(MockHfiEnv *env) {
    volatile uint32_t *q0 = env->mem.ptr + 6;
    volatile uint32_t *q1 = env->mem.ptr + 6 + 12;
    volatile uint32_t *data0 = env->mem.ptr + 1024;
    volatile uint32_t *data1 = env->mem.ptr + 2048;

    const uint32_t r0 = q0[10];
    const uint32_t w0 = q0[11];
    if (r0 != w0) {
      const uint32_t cmd_hdr = data0[r0];
      q0[10] = w0;  // consume request
      const uint32_t w1 = q1[11];
      const uint32_t seq = (cmd_hdr >> 20) & 0xfffu;
      data1[(w1 + 0) & 1023u] = (seq << 20) | (3u << 8) | 101u;  // reply packet
      data1[(w1 + 1) & 1023u] = cmd_hdr;
      data1[(w1 + 2) & 1023u] = 0u;  // firmware_error = 0
      data1[(w1 + 3) & 1023u] = 0xfafafafau;
      q1[11] = (w1 + 4u) & 1023u;
    }
  }

  static int onNotify(void *cookie) {
    auto *env = static_cast<MockHfiEnv *>(cookie);
    ++env->notifies;
    if (env->auto_ack)
      writeAck(env);
    return 0;
  }

  static int nowUs(void *cookie, uint64_t *out) {
    auto *env = static_cast<MockHfiEnv *>(cookie);
    *out = env->clock_us;
    return 0;
  }

  static int waitUs(void *cookie, unsigned us) {
    auto *env = static_cast<MockHfiEnv *>(cookie);
    env->clock_us += env->stall_jump_us ? env->stall_jump_us : us;
    if (env->deferred_ack) {
      writeAck(env);
      env->auto_ack = true;
      env->deferred_ack = false;
    }
    return 0;
  }

  static int checkHealth(void *) { return 0; }
};

AdrenoHfiStartupConfig makeMinimalConfig() {
  AdrenoHfiStartupConfig cfg{};
  cfg.gpu_count = 2;
  cfg.gpu[0] = {0, 0};
  cfg.gpu[1] = {255000000ull, 1};
  cfg.gmu_count = 2;
  cfg.gmu[0] = {0, 0};
  cfg.gmu[1] = {200000000ull, 1};
  cfg.bandwidth_count = 1;
  cfg.cnoc_count = 1;
  cfg.ddr_count = 1;
  cfg.cnoc_addresses[0] = 0x50030u;
  cfg.cnoc_data[0][0] = 1u;
  cfg.ddr_addresses[0] = 0x50000u;
  cfg.ddr_data[0][0] = 1u;
  cfg.acd_enable_mask = 0u;
  cfg.enable_ifpc = 0u;
  return cfg;
}

}  // namespace

int main() {
  const AdrenoHfiStartupConfig cfg = makeMinimalConfig();

  // 1. Stage-1 clock-budget timeout (simulates 167ms preemption stall > 50ms budget).
  {
    MockHfiEnv env;
    env.stall_jump_us = 167000;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    AdrenoHfiStartup startup{};
    AdrenoHfiStartupResult res{};
    const AdrenoHfiStartupServices svc{&env, MockHfiEnv::nowUs, MockHfiEnv::waitUs, MockHfiEnv::checkHealth,
                                       1000, 100, 50000, 2000000};
    const AdrenoHfiStartupStatus st = AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &res);
    CHECK(st == AdrenoHfiStartupTimeout);
    CHECK(res.stage == AdrenoHfiStagePerformance);
    CHECK(res.transport_status == AdrenoHfiEmpty);
    CHECK(res.published_commands == 1u);
    CHECK(res.acknowledged_stages == 0u);
    CHECK(res.first_cmd_before_rw[0] == 0u && res.first_cmd_before_rw[1] == 0u);
    CHECK(res.first_cmd_before_rw[2] == 0u && res.first_cmd_before_rw[3] == 0u);
    // Stage 1 (id=4, 58 payload words + 1 hdr = 59 -> padded to 60 words), GMU read=0, MSGQ=0/0.
    CHECK(res.first_cmd_after_rw[0] == 0u && res.first_cmd_after_rw[1] == 60u);
    CHECK(res.first_cmd_after_rw[2] == 0u && res.first_cmd_after_rw[3] == 0u);
    CHECK(res.first_cmd_poll_reads == 2u);
    CHECK(res.first_cmd_elapsed_us == 167000ull);
    CHECK(startup.poisoned == 1u && hfi.poisoned == 1u);

    // No blind resend allowed once poisoned.
    const unsigned prev_notifies = env.notifies;
    AdrenoHfiStartupResult retry_res{};
    CHECK(AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &retry_res) == AdrenoHfiStartupPoisoned);
    CHECK(env.notifies == prev_notifies);
  }

  // 2. Stage-1 poll-count exhaustion timeout.
  {
    MockHfiEnv env;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    AdrenoHfiStartup startup{};
    AdrenoHfiStartupResult res{};
    const AdrenoHfiStartupServices svc{&env, MockHfiEnv::nowUs, MockHfiEnv::waitUs, MockHfiEnv::checkHealth,
                                       5, 100, 50000, 2000000};
    CHECK(AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &res) == AdrenoHfiStartupTimeout);
    CHECK(res.stage == AdrenoHfiStagePerformance);
    CHECK(res.first_cmd_poll_reads == 5u);
    CHECK(res.first_cmd_elapsed_us == 400ull);
    CHECK(res.first_cmd_after_rw[1] == 60u && res.first_cmd_after_rw[3] == 0u);
    CHECK(startup.poisoned == 1u && hfi.poisoned == 1u);
  }

  // 3. Clean completion records consumed CMDQ + advanced MSGQ on stage 1 without poisoning.
  {
    MockHfiEnv env;
    env.auto_ack = true;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    AdrenoHfiStartup startup{};
    AdrenoHfiStartupResult res{};
    const AdrenoHfiStartupServices svc{&env, MockHfiEnv::nowUs, MockHfiEnv::waitUs, MockHfiEnv::checkHealth,
                                       100, 100, 50000, 2000000};
    CHECK(AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &res) == AdrenoHfiStartupSuccess);
    CHECK(res.stage == AdrenoHfiStageComplete);
    CHECK(res.first_cmd_poll_reads == 1u);
    CHECK(res.first_cmd_before_rw[0] == 0u && res.first_cmd_before_rw[1] == 0u);
    CHECK(res.first_cmd_after_rw[0] == 60u && res.first_cmd_after_rw[1] == 60u);
    CHECK(res.first_cmd_after_rw[2] == 4u && res.first_cmd_after_rw[3] == 4u);
    CHECK(startup.poisoned == 0u && hfi.poisoned == 0u);
  }

  // 4. CPU preempted >50ms AFTER GMU wrote valid ACK: next poll drains ACK instead of false timeout.
  {
    MockHfiEnv env;
    env.stall_jump_us = 167000;
    env.deferred_ack = true;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    AdrenoHfiStartup startup{};
    AdrenoHfiStartupResult res{};
    const AdrenoHfiStartupServices svc{&env, MockHfiEnv::nowUs, MockHfiEnv::waitUs, MockHfiEnv::checkHealth,
                                       100, 100, 50000, 2000000};
    CHECK(AdrenoHfiStartupRun(&startup, &hfi, &cfg, &svc, &res) == AdrenoHfiStartupSuccess);
    CHECK(res.stage == AdrenoHfiStageComplete);
    CHECK(res.first_cmd_poll_reads == 2u);
    CHECK(res.first_cmd_elapsed_us == 167000ull);
    CHECK(res.first_cmd_after_rw[0] == 60u && res.first_cmd_after_rw[1] == 60u);
    CHECK(res.first_cmd_after_rw[2] == 4u && res.first_cmd_after_rw[3] == 4u);
    CHECK(startup.poisoned == 0u && hfi.poisoned == 0u);
  }

  // 5. Sequence numbers wrap 1..4095 -> 1 and NEVER emit seq=0.
  {
    MockHfiEnv env;
    env.auto_ack = true;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    uint32_t out[16] = {};
    size_t count = 0;
    uint32_t err = 0;
    uint32_t wire = 0;
    for (unsigned step = 1; step <= 4096u; ++step) {
      CHECK(AdrenoHfiSend(&hfi, 30, nullptr, 0, &wire) == AdrenoHfiSuccess);
      const uint32_t seq = (wire >> 20) & 0xfffu;
      CHECK(seq != 0u);
      const uint32_t expected = ((step - 1u) % 4095u) + 1u;
      CHECK(seq == expected);
      CHECK(AdrenoHfiPoll(&hfi, out, 16, &count, &err) == AdrenoHfiSuccess);
      CHECK(err == 0u && hfi.poisoned == 0u);
    }
  }

  // 6. Non-fatal firmware error ACK returns AdrenoHfiFirmwareError WITHOUT poisoning.
  {
    MockHfiEnv env;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    uint32_t wire = 0, out[16] = {}, err = 0;
    size_t count = 0;
    CHECK(AdrenoHfiSend(&hfi, 30, nullptr, 0, &wire) == AdrenoHfiSuccess);
    volatile uint32_t *q0 = env.mem.ptr + 6;
    volatile uint32_t *q1 = env.mem.ptr + 6 + 12;
    volatile uint32_t *data1 = env.mem.ptr + 2048;
    q0[10] = q0[11];
    const uint32_t w1 = q1[11];
    const uint32_t seq = (wire >> 20) & 0xfffu;
    data1[(w1 + 0) & 1023u] = (seq << 20) | (3u << 8) | 101u;
    data1[(w1 + 1) & 1023u] = wire;
    data1[(w1 + 2) & 1023u] = 0x55u;  // non-fatal firmware error code
    data1[(w1 + 3) & 1023u] = 0xfafafafau;
    q1[11] = (w1 + 4u) & 1023u;
    CHECK(AdrenoHfiPoll(&hfi, out, 16, &count, &err) == AdrenoHfiFirmwareError);
    CHECK(err == 0x55u);
    CHECK(hfi.poisoned == 0u && hfi.pending_header == 0u);
    CHECK(q1[10] == q1[11]);

    // Subsequent command on the same instance succeeds cleanly.
    env.auto_ack = true;
    err = 0;
    CHECK(AdrenoHfiExchange(&hfi, 30, nullptr, 0, 8, nullptr, out, 16, &count, &err) == AdrenoHfiSuccess);
    CHECK(err == 0u && hfi.poisoned == 0u);
  }

  // 7. Oversized unsolicited F2H packet (count=20) is skipped cleanly without poisoning.
  {
    MockHfiEnv env;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    uint32_t wire = 0, out[16] = {}, err = 0;
    size_t count = 0;
    CHECK(AdrenoHfiSend(&hfi, 30, nullptr, 0, &wire) == AdrenoHfiSuccess);
    volatile uint32_t *q0 = env.mem.ptr + 6;
    volatile uint32_t *q1 = env.mem.ptr + 6 + 12;
    volatile uint32_t *data1 = env.mem.ptr + 2048;
    q0[10] = q0[11];
    uint32_t w1 = q1[11];
    data1[(w1 + 0) & 1023u] = (0x123u << 20) | (20u << 8) | 100u;  // oversized F2H error/log msg
    data1[(w1 + 1) & 1023u] = 0xdeadbeefu;
    data1[(w1 + 2) & 1023u] = 0x77u;
    w1 = (w1 + 20u) & 1023u;
    const uint32_t seq = (wire >> 20) & 0xfffu;
    data1[(w1 + 0) & 1023u] = (seq << 20) | (3u << 8) | 101u;
    data1[(w1 + 1) & 1023u] = wire;
    data1[(w1 + 2) & 1023u] = 0u;
    data1[(w1 + 3) & 1023u] = 0xfafafafau;
    w1 = (w1 + 4u) & 1023u;
    q1[11] = w1;
    CHECK(AdrenoHfiPoll(&hfi, out, 16, &count, &err) == AdrenoHfiSuccess);
    CHECK(hfi.poisoned == 0u && hfi.skipped == 1u && hfi.skipped_code == 0x77u);
  }

  // 8. Oversized matching reply (count=20) clears pending_header without poisoning.
  {
    MockHfiEnv env;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    uint32_t wire = 0, out[16] = {}, err = 0;
    size_t count = 0;
    CHECK(AdrenoHfiSend(&hfi, 30, nullptr, 0, &wire) == AdrenoHfiSuccess);
    volatile uint32_t *q0 = env.mem.ptr + 6;
    volatile uint32_t *q1 = env.mem.ptr + 6 + 12;
    volatile uint32_t *data1 = env.mem.ptr + 2048;
    q0[10] = q0[11];
    uint32_t w1 = q1[11];
    const uint32_t seq = (wire >> 20) & 0xfffu;
    data1[(w1 + 0) & 1023u] = (seq << 20) | (20u << 8) | 101u;
    data1[(w1 + 1) & 1023u] = wire;
    data1[(w1 + 2) & 1023u] = 0u;
    q1[11] = (w1 + 20u) & 1023u;
    CHECK(AdrenoHfiPoll(&hfi, out, 16, &count, &err) == AdrenoHfiCorrupt);
    CHECK(hfi.poisoned == 0u && hfi.pending_header == 0u);
    CHECK(q1[10] == q1[11]);

    env.auto_ack = true;
    CHECK(AdrenoHfiExchange(&hfi, 30, nullptr, 0, 8, nullptr, out, 16, &count, &err) == AdrenoHfiSuccess);
    CHECK(hfi.poisoned == 0u);
  }

  // 9. Oversized unsolicited non-error packet (count=21, id!=100, word1=0) is skipped cleanly without poisoning or Corrupt.
  {
    MockHfiEnv env;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    uint32_t wire = 0, out[16] = {}, err = 0;
    size_t count = 0;
    CHECK(AdrenoHfiSend(&hfi, 30, nullptr, 0, &wire) == AdrenoHfiSuccess);
    volatile uint32_t *q0 = env.mem.ptr + 6;
    volatile uint32_t *q1 = env.mem.ptr + 6 + 12;
    volatile uint32_t *data1 = env.mem.ptr + 2048;
    q0[10] = q0[11];
    uint32_t w1 = q1[11];
    data1[(w1 + 0) & 1023u] = (0x042u << 20) | (21u << 8) | 102u;  // oversized unsolicited event packet
    data1[(w1 + 1) & 1023u] = 0u;                                  // zero word1 must not falsely match
    data1[(w1 + 2) & 1023u] = 0x88u;
    w1 = (w1 + 24u) & 1023u;
    const uint32_t seq = (wire >> 20) & 0xfffu;
    data1[(w1 + 0) & 1023u] = (seq << 20) | (3u << 8) | 101u;
    data1[(w1 + 1) & 1023u] = wire;
    data1[(w1 + 2) & 1023u] = 0u;
    data1[(w1 + 3) & 1023u] = 0xfafafafau;
    w1 = (w1 + 4u) & 1023u;
    q1[11] = w1;
    CHECK(AdrenoHfiPoll(&hfi, out, 16, &count, &err) == AdrenoHfiSuccess);
    CHECK(hfi.poisoned == 0u && hfi.skipped == 1u && hfi.skipped_code == 0x88u && err == 0u);
  }

  // 10. Recoverable transient AdrenoHfiExchange() timeout (B15): clears pending_header WITHOUT
  //     poisoning, and a subsequent exchange skips any late reply to the timed-out sequence cleanly.
  {
    MockHfiEnv env;
    AdrenoHfi hfi{};
    CHECK(AdrenoHfiInitializeStopped(&hfi, env.mem.ptr, 16384, 0x60800000ull, &env, MockHfiEnv::onNotify) ==
          AdrenoHfiSuccess);
    uint32_t out[16] = {}, err = 0;
    size_t count = 0;
    const uint32_t vote1[3] = {1u, 8u, 6u};
    CHECK(AdrenoHfiExchange(&hfi, 30, vote1, 3, 4, nullptr, out, 16, &count, &err) == AdrenoHfiTimeout);
    CHECK(hfi.poisoned == 0u);
    CHECK(hfi.pending_header == 0u);

    // Late reply for the timed-out command arrives in MSGQ before the next exchange.
    MockHfiEnv::writeAck(&env);
    env.auto_ack = true;
    const uint32_t vote2[3] = {1u, 11u, 6u};
    CHECK(AdrenoHfiExchange(&hfi, 30, vote2, 3, 8, nullptr, out, 16, &count, &err) == AdrenoHfiSuccess);
    CHECK(hfi.poisoned == 0u && hfi.pending_header == 0u && hfi.skipped == 1u && err == 0u);
  }

  if (gFails)
    return 1;
  std::puts("muyu_hfi_startup_host: ALL PASSED");
  return 0;
}
