// SPDX-License-Identifier: BSD-2-Clause-Patent
// Counter checks for the isolated Dense3 device probe. No new RPCs or ABI.
#pragma once
#include "muyu_cdsprpc.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    MuyuCdspStats driver;
    uint64_t rpc, exits, listener_retries, remote_retries;
} Dense3Counters;

typedef struct {
    bool comparable, balanced, classified, clean;
    uint64_t total, ok, nonzero, faults, rejections, maps, unmaps;
    uint64_t rpc, exits, listener_retries, remote_retries, unmatched;
} Dense3Delta;

// A clean exit accounts for one listener return. A retry counter is
// incremented only for a booked, unsent call, before the next attempt.
// Driver counts cover the device, process counts cover this test. Matching
// totals are a consistency check, never attribution to a particular caller.
static inline Dense3Delta dense3_delta(const Dense3Counters *a, const Dense3Counters *b,
                                     uint64_t frames) {
    Dense3Delta d = {0};
    if (a->driver.abi_version != MUYU_CDSP_ABI_VERSION ||
        b->driver.abi_version != a->driver.abi_version ||
        b->driver.boot_attempts != a->driver.boot_attempts ||
        b->driver.boot_successes != a->driver.boot_successes) return d;
#define DELTA(field, member) do { \
    if (b->member < a->member) return (Dense3Delta){0}; \
    d.field = b->member - a->member; \
} while (0)
    DELTA(total, driver.invoke_total);
    DELTA(ok, driver.invoke_ok);
    DELTA(nonzero, driver.invoke_err);
    DELTA(faults, driver.fault_count);
    DELTA(rejections, driver.vpu_gate_rejections);
    DELTA(maps, driver.mmap_total);
    DELTA(unmaps, driver.munmap_total);
    DELTA(rpc, rpc);
    DELTA(exits, exits);
    DELTA(listener_retries, listener_retries);
    DELTA(remote_retries, remote_retries);
#undef DELTA
    d.comparable = true;
    d.balanced = d.total >= d.ok && d.total - d.ok == d.nonzero;
    if (!d.balanced || d.exits > d.nonzero) return d;
    uint64_t left = d.nonzero - d.exits;
    if (d.listener_retries > left) return d;
    left -= d.listener_retries;
    if (d.remote_retries > left) return d;
    d.unmatched = left - d.remote_retries;
    d.classified = true;
    // Same isolated-worker contract as coreml/measure_dense3.m, including
    // warmup predictions. A recovered busy attempt is still a retry.
    d.clean = frames && d.rpc == frames && d.exits && d.exits <= frames &&
              !d.faults && !d.rejections && !d.unmatched &&
              !d.listener_retries && !d.remote_retries &&
              d.maps == d.unmaps && d.exits <= UINT64_MAX / 12 &&
              d.maps == 3 * d.exits && d.ok >= d.rpc && d.ok - d.rpc == 12 * d.exits;
    return d;
}
