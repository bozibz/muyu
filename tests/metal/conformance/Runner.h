// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs one case in a process of its own, so that a crash or a hang is that case's result and nobody else's.
#pragma once
#include <string>
#include <vector>

// What a case tells its runner, on a descriptor of its own.
constexpr int reportDescriptor = 3;
enum Report : char { Passed = 'P', Failed = 'F', Refused = 'R', Mismatched = 'M' };
void report(Report kind, const char *text);

struct Outcome {
    bool passed;
    std::string reason;
};
// Starts the program with these arguments, and kills it with everything it started when its time is up.
Outcome runApart(const std::vector<std::string> &arguments, int seconds);

// Starts a program that has the given descriptors of ours under other numbers. An errno value, or zero.
struct Descriptor {
    int given, as;
};
int spawn(const std::vector<std::string> &arguments, const std::vector<Descriptor> &descriptors, bool ownGroup, int *process);
