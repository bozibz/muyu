#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inject synchronous DRV2 failures through both MuyuThermal send paths."""
import os
from pathlib import Path
import subprocess
import tempfile


def test_governor_transactions():
    source = Path(__file__).resolve().parents[2] / "drivers/soc/thermal/MuyuThermal.cpp"
    cpp = source.read_text()
    def part(start, end):
        where = cpp.index(start)
        return cpp[where:cpp.index(end, where)]
    harness = r'''
#define MUYU_THERMAL_POLICY_HOST_TEST 1
#include "MuyuThermal.cpp"
#include <cassert>
#include <cstring>
using namespace muyu_thermal;
using namespace muyu_thermal_policy;
struct IOService {
    bool confirmed = false;
    uint32_t ddr = ~0u;
    void setProperty(const char *key, bool b) {
        if (!strcmp(key,"BusVoteConfirmed")) confirmed = b;
    }
    void setProperty(const char *key, uint32_t n, unsigned) {
        if (!strcmp(key,"BusDdrIdx")) ddr=n;
    }
    void setProperty(const char *, const char *) {}
    void removeProperty(const char *key) { if (!strcmp(key,"BusDdrIdx")) ddr=~0u; }
};
static unsigned gBusSleepEpoch, gSystemSleeping, gThermalSleepCount;
static int answer;
static bool race;
static unsigned sent;
static uint64_t ticks;
static uint64_t uptimeMs() { return ticks; }
static void IOLog(const char *, ...) {}
''' + part('struct MuyuRpmhCmd {', 'int piano_rpmh_write_batch(') + part(
        'struct RpmhDynamicRails {', 'struct RpmhDynamicMm0 {') + r'''
int piano_rpmh_write_batch(uint32_t state, const MuyuRpmhCmd *commands, uint32_t count) {
    assert(state == kRpmhStateActive);
    assert(count == (gDynamicRails.valid ? 5 : 3));
    assert(commands[0].addr == kBcmMc0Addr && commands[1].addr == kBcmSh1Addr);
    ++sent;
    if (race) ++gBusSleepEpoch;
    return answer;
}
''' + part('static __attribute__((noinline)) int applyBusOpp(',
           'static __attribute__((noinline)) void applyBusSleepRelease(') + r'''
int main() {
    BusCommit s;
    IOService registry;
    bool seen[3] = {};
    uint32_t transactions = 0;
    const auto send = [&](BusTarget target) {
        submitBusTarget(&registry, s, target, transactions, seen, false);
    };
    for (bool rails : {true, false}) {
        gDynamicRails.valid = rails;
        for (auto target : {BusTarget::indexed(8,5), BusTarget::indexed(0,0),
                            BusTarget::legacy(BusTier::High), BusTarget::legacy(BusTier::Idle)}) {
            const auto before = sent;
            answer = 49;
            send(target);
            assert(!s.confirmed && !registry.confirmed && registry.ddr == ~0u && s.retryAt > ticks);
            send(target);
            assert(sent == before + 1);
            answer = 0;
            ticks = s.retryAt;
            send(target);
            send(target);
            assert(sent == before + 2 && registry.confirmed && s.confirmed);
            if (target.byIndex) assert(registry.ddr == target.ddr);
            s.invalidate();
            ++gThermalSleepCount;
            race = true;
            send(target);
            assert(!registry.confirmed && !s.confirmed);
            race = false;
            send(target);
            assert(s.confirmed && registry.confirmed && transactions == sent);
            gSystemSleeping = 1;
            s.invalidate();
            send(target);
            assert(sent == before + 4 && !s.confirmed);
            gSystemSleeping = 0;
        }
    }
}
'''
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'bus'
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++20", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-function", "-fsanitize=address,undefined", "-I",
                        str(source.parent), "-x", "c++", "-", "-o", exe], input=harness, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    test_governor_transactions()
