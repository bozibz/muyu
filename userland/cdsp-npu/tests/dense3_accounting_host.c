// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "dense3_accounting.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    Dense3Counters a = {
        .driver = {.abi_version = MUYU_CDSP_ABI_VERSION, .boot_attempts = 2, .boot_successes = 1,
                   .invoke_total = 111, .invoke_ok = 109, .invoke_err = 2,
                   .mmap_total = 18, .munmap_total = 18},
        .rpc = 17, .exits = 3, .listener_retries = 2, .remote_retries = 1
    };
    Dense3Counters b = a;
    b.driver.invoke_total += 92;
    b.driver.invoke_ok += 88;
    b.driver.invoke_err += 4;
    b.driver.mmap_total += 12;
    b.driver.munmap_total += 12;
    b.rpc += 40;
    b.exits += 4;
    Dense3Delta d = dense3_delta(&a, &b, 40);
    assert(d.comparable && d.balanced && d.classified && d.clean);
    assert(d.exits == 4 && d.nonzero == 4 && !d.unmatched && d.ok == 88 && d.total == 92);
    assert(!dense3_delta(&a, &b, 32).clean); // ignoring the eight warmups
    for (int i = 0; i < 9; ++i) {
        Dense3Counters x = b;
        switch (i) {
        case 0: ++x.driver.boot_attempts; break;
        case 1: ++x.driver.boot_successes; break;
        case 2: ++x.driver.abi_version; break;
        case 3: x.driver.invoke_total = 0; break;
        case 4: x.listener_retries = 0; break;
        case 5: x.remote_retries = 0; break;
        case 6: x.driver.mmap_total = 0; break;
        case 7: x.rpc = 0; break;
        default: x.exits = 0; break;
        }
        d = dense3_delta(&a, &x, 40);
        assert(!d.comparable && !d.clean && !d.classified);
    }
    for (int i = 0; i < 6; ++i) {
        Dense3Counters x = b;
        if (i == 0) ++x.driver.mmap_total;
        if (i == 1) ++x.driver.fault_count;
        if (i == 2) ++x.driver.vpu_gate_rejections;
        if (i == 3) ++x.driver.invoke_total;
        if (i == 4) { ++x.driver.invoke_ok; ++x.driver.invoke_total; }
        if (i == 5) { ++x.driver.mmap_total; ++x.driver.munmap_total; }
        d = dense3_delta(&a, &x, 40);
        assert(d.comparable && !d.clean);
        if (i == 3) assert(!d.balanced && !d.classified);
    }
    // Equal totals admit multiple diagnoses. Never classify a fifth
    // return as a retry without a measured process counter increment.
    ++b.driver.invoke_total;
    ++b.driver.invoke_err;
    d = dense3_delta(&a, &b, 40);
    assert(d.total == 93 && d.nonzero == 5 && d.unmatched == 1 && !d.clean);
    for (int source = 0; source < 2; ++source) {
        Dense3Counters x = b;
        if (source) ++x.remote_retries;
        else ++x.listener_retries;
        d = dense3_delta(&a, &x, 40);
        assert(d.balanced && d.classified && !d.clean && !d.unmatched && d.nonzero == 5);
        ++x.listener_retries;
        d = dense3_delta(&a, &x, 40);
        assert(!d.classified && !d.clean);
    }
    b.listener_retries = UINT64_MAX;
    assert(!dense3_delta(&a, &b, 40).classified);
    puts("Dense3 accounting: clean, unexplained, retries, lifecycle, resets and inconsistent counts passed");
}
