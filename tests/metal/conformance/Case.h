// SPDX-License-Identifier: BSD-2-Clause-Patent
// A case is a function that returns when the device behaves as Metal documents. Each runs in a process of its own, so it may leave
// anything behind, and it reports from any thread.
#pragma once
#import <Foundation/Foundation.h>
#include <vector>

struct Case {
    const char *name;                                      // "group.what-it-shows"
    void (*run)();
    int seconds;                                           // after which it counts as hung
};
std::vector<Case> &cases();

struct CaseEntry {
    CaseEntry(void (*run)(), const char *name, int seconds = 30) { cases().push_back({name, run, seconds}); }
};
#define JOIN_(a, b) a##b
#define JOIN(a, b) JOIN_(a, b)
// CASE("group.name") { ... } or CASE("group.name", seconds) { ... }
#define CASE(...)                                                         \
    static void JOIN(run, __LINE__)();                                    \
    static const CaseEntry JOIN(entry, __LINE__)(JOIN(run, __LINE__), __VA_ARGS__); \
    static void JOIN(run, __LINE__)()

// Ends the case.
[[noreturn]] void fail(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
// Ends it as passed: the device said it has no such feature, and refused it with a reason.
[[noreturn]] void refused(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
// Notes a mismatch and goes on; the case fails when it returns.
void mismatch(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
#define expect(condition, ...) ((condition) ? (void)0 : mismatch(__VA_ARGS__))
#define require(condition, ...) ((condition) ? (void)0 : fail(__VA_ARGS__))

// The same program in another process, running one of the functions named by PARTNER. It has the ports it was given and a channel
// back; its failures are the case's.
struct Channel {
    int descriptor;
    void send(uint64_t value) const;
    uint64_t receive() const;
};
using Part = void (*)(Channel, const std::vector<mach_port_t> &ports);
struct Partner {
    Channel channel;
    pid_t process;
    Partner(const char *part, const std::vector<mach_port_t> &ports = {});
    void finish();                                         // waits until the part has returned
};
struct PartnerEntry {
    PartnerEntry(const char *name, Part part);
};
#define PARTNER(name)                                                     \
    static void name(Channel channel, const std::vector<mach_port_t> &ports); \
    static const PartnerEntry JOIN(partner, __LINE__)(#name, name);       \
    static void name(Channel channel, [[maybe_unused]] const std::vector<mach_port_t> &ports)
