// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "EchoReference.h"

// Matches the backend's explicit storage lifetime without an IOKit allocator.
struct TestEcho final : muyuaudio::EchoReference {
    Storage memory{};
    TestEcho() { (void)attach(&memory); }
    TestEcho(const TestEcho &) = delete;
    TestEcho &operator=(const TestEcho &) = delete;
};
