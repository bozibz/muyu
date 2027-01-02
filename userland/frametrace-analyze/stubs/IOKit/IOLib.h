// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stub for FrameTrace.h unit testing only.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>

struct MockTraceEnv {
    uint64_t now_ticks = 1000;
    uint32_t numer = 125;
    uint32_t denom = 3;
    uint64_t alloc_calls = 0;
    uint64_t alloc_bytes = 0;
    uint64_t free_calls = 0;
    uint64_t delay_calls = 0;
    uint64_t delay_total_us = 0;
    bool fail_alloc = false;
    void (*on_delay)(void *) = nullptr;
    void *on_delay_ctx = nullptr;
};

inline MockTraceEnv &mockTraceEnv() {
    static MockTraceEnv env;
    return env;
}

inline void *IOMallocZeroData(size_t bytes) {
    auto &e = mockTraceEnv();
    ++e.alloc_calls;
    if (e.fail_alloc) return nullptr;
    e.alloc_bytes += bytes;
    return std::calloc(1, bytes);
}

inline void IOFreeData(void *ptr, size_t) {
    auto &e = mockTraceEnv();
    ++e.free_calls;
    std::free(ptr);
}

inline void IODelay(unsigned us) {
    auto &e = mockTraceEnv();
    ++e.delay_calls;
    e.delay_total_us += us;
    if (e.on_delay) e.on_delay(e.on_delay_ctx);
}

#ifndef bzero
#define bzero(p, n) std::memset((p), 0, (n))
#endif
