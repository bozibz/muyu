// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal conformance: whether a device does what Metal documents, seen through the public API only.
//
//   metal-conformance [--driver BUNDLE] [--list | NAME...]
//
// Without --driver it tests the system's device; with it, that driver bundle's device, loaded into this program only. NAME is a case
// or a group ("draw", "draw.base-vertex"); without one every case runs except the group "fault", which hangs and faults the GPU on
// purpose. Each case prints "PASS name time" or "FAIL name time reason". The exit status is 1 when any failed.
#import "Case.h"
#import "Gpu.h"
#import "MetalDevice.h"
#import "Runner.h"

#include <mach/mach_error.h>
#include <map>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

std::vector<Case> &cases() {
    static std::vector<Case> all;
    return all;
}

namespace {

constexpr int channelDescriptor = 4;                       // a partner's end of its channel

NSString *driverPath;
const char *program;

std::map<std::string, Part> &parts() {
    static std::map<std::string, Part> all;
    return all;
}

NSString *formatted(NSString *format, va_list arguments) {
    return [[NSString alloc] initWithFormat:format arguments:arguments];
}

std::vector<std::string> commandLine(const char *mode, const char *name) {
    std::vector<std::string> arguments = {program};
    if (driverPath) arguments.insert(arguments.end(), {"--driver", driverPath.UTF8String});
    arguments.insert(arguments.end(), {mode, name});
    return arguments;
}

// Runs the body with the device open, and ends this process: nothing a driver does at exit is a case's business.
[[noreturn]] void runHere(void (^body)(void)) {
    @autoreleasepool {
        @try {
            NSString *problem;
            device = openMetalDevice(driverPath, &problem);
            require(device, @"%@", problem);
            queue = [device newCommandQueue];
            require(queue, @"the device made no command queue");
            body();
        } @catch (NSException *exception) {
            fail(@"%@", exception.reason ?: exception.name);
        }
    }
    _exit(0);
}

[[noreturn]] void runPart(const char *name) {
    mach_port_array_t registered;
    mach_msg_type_number_t count = 0;
    mach_ports_lookup(mach_task_self(), &registered, &count);
    std::vector<mach_port_t> ports(registered, registered + count);
    runHere(^{ parts().at(name)(Channel{channelDescriptor}, ports); });
}

bool selected(const Case &test, NSArray<NSString *> *names) {
    NSString *name = @(test.name);
    if (!names.count) return ![name hasPrefix:@"fault."];
    for (NSString *wanted in names)
        if ([name isEqualToString:wanted] || [name hasPrefix:[wanted stringByAppendingString:@"."]]) return true;
    return false;
}

int runSelected(NSArray<NSString *> *names) {
    int passed = 0, failed = 0;
    for (const Case &test : cases()) {
        if (!selected(test, names)) continue;
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        Outcome outcome = runApart(commandLine("--case", test.name), test.seconds);
        printf("%s %-34s %5.1f s  %s\n", outcome.passed ? "PASS" : "FAIL", test.name,
               double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9, outcome.reason.c_str());
        fflush(stdout);
        (outcome.passed ? passed : failed)++;
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed || !passed;
}

}  // namespace

void fail(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    report(Failed, formatted(format, arguments).UTF8String);
    _exit(1);
}

void refused(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    report(Refused, formatted(format, arguments).UTF8String);
    _exit(0);
}

void mismatch(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    report(Mismatched, formatted(format, arguments).UTF8String);
    va_end(arguments);
}

void Channel::send(uint64_t value) const {
    require(write(descriptor, &value, sizeof value) == sizeof value, @"the other process is gone");
}

uint64_t Channel::receive() const {
    uint64_t value;
    require(read(descriptor, &value, sizeof value) == sizeof value, @"the other process is gone");
    return value;
}

PartnerEntry::PartnerEntry(const char *name, Part part) { parts()[name] = part; }

Partner::Partner(const char *part, const std::vector<mach_port_t> &ports) {
    int ends[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, ends), @"socketpair: %s", strerror(errno));
    // A spawned task inherits its parent's registered ports.
    kern_return_t registered = mach_ports_register(mach_task_self(), const_cast<mach_port_t *>(ports.data()), mach_msg_type_number_t(ports.size()));
    require(!registered, @"the ports cannot be handed on: %s", mach_error_string(registered));
    int error = spawn(commandLine("--part", part), {{ends[1], channelDescriptor}}, false, &process);
    require(!error, @"spawning %s: %s", part, strerror(error));
    close(ends[1]);
    channel.descriptor = ends[0];
}

void Partner::finish() {
    int status;
    waitpid(process, &status, 0);
    require(WIFEXITED(status) && !WEXITSTATUS(status), @"the other process %s",
            WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "failed");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        program = NSBundle.mainBundle.executablePath.UTF8String;
        signal(SIGPIPE, SIG_IGN);                          // a partner that is gone is found by the write that fails
        NSMutableArray<NSString *> *names = [NSMutableArray array];
        for (int i = 1; i < argc; i++) {
            std::string argument = argv[i];
            const char *next = i + 1 < argc ? argv[i + 1] : nullptr;
            if (argument == "--driver" && next) {
                driverPath = @(argv[++i]);
            } else if (argument == "--case" && next) {
                for (const Case &test : cases())
                    if (!strcmp(test.name, next))
                        runHere(^{
                            test.run();
                            report(Passed, "");
                        });
                return 2;
            } else if (argument == "--part" && next) {
                runPart(next);
            } else if (argument == "--list") {
                for (const Case &test : cases()) puts(test.name);
                return 0;
            } else if (argument[0] == '-') {
                fprintf(stderr, "usage: %s [--driver BUNDLE] [--list | NAME...]\n", program);
                return 2;
            } else {
                [names addObject:@(argv[i])];
            }
        }
        return runSelected(names);
    }
}
