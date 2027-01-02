// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included only by the portable CaptureHardware.cpp test target.
#pragma once
#include <stdint.h>
#include <string>
#include <unordered_map>

constexpr bool kOSBooleanTrue = true, kOSBooleanFalse = false;

struct IOService {
    std::unordered_map<std::string, uint64_t> numbers;
    std::unordered_map<std::string, std::string> strings;
    void setProperty(const char *name, uint64_t value, unsigned) { numbers[name] = value; }
    void setProperty(const char *name, bool value) { numbers[name] = value; }
    void setProperty(const char *name, const char *value) { strings[name] = value ? value : ""; }
};
