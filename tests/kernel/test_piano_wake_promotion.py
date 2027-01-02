#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the post-series PMRD wake block without any driver notification."""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(arm64: Path):
    source = (arm64.parents[1] / "iokit/Kernel/IOPMrootDomain.cpp").read_text()
    start = source.index("const bool human =", source.index('setProperty("piano-wake-reason"'))
    end = source.index("piano_sleep_system_up(", start)
    cpp = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
static uint32_t timer;
static bool marker;
static unsigned requests;
static bool PE_parse_boot_argn(const char *key, uint32_t *value, size_t size) {
    assert(!strcmp(key,"piano-sleep-test-light") && size == sizeof(timer));
    *value = timer;
    return timer != 0;
}
struct Root {
    void setProperty(const char *key, bool value) {
        assert(!strcmp(key,"muyu-wake-promoted"));
        marker = value;
    }
    void requestUserActive(Root *, const char *) { ++requests; }
    void check(const char *piano_reason, bool clamshellClosed, bool expected, bool promoted) {
        const char *piano_name = piano_reason;
        const int kFullWakeReasonLocalUser = 1;
        bool wranglerTickled = false;
        int fullWakeReason = 0;
        requests = 0;
        marker = !promoted;
""" + source[start:end] + r"""
        assert(wranglerTickled == expected && fullWakeReason == expected);
        assert(requests == unsigned(expected) && marker == promoted);
    }
};
int main() {
    Root root;
    root.check("power-key", false, true, true);
    root.check("power-key", true, false, false);
    root.check("lid", true, true, true);
    root.check("timer", false, false, false);
    timer = 1;
    root.check("timer", false, true, false);
    root.check("cancelled", false, false, false);
    root.check("irq", false, false, false);
    root.check("usb", false, false, false);
    root.check("aborted", false, false, false);
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "promotion"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-x", "c++", "-", "-o", binary],
                       input=cpp, text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
