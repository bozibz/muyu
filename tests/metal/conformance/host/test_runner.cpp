// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the runner makes of cases that pass, fail, crash, hang and go away. This program is its own cases.
#include "../Runner.h"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>

static int behave(const std::string &how) {
    if (how == "pass") report(Passed, "");
    if (how == "refuse") report(Refused, "no such unit");
    if (how == "fail") report(Failed, "3, not 4");
    if (how == "mismatches") {
        for (char name[] = "a"; name[0] <= 'f'; name[0]++) report(Mismatched, name);
        report(Passed, "");
    }
    if (how == "crash") {
        fputs("first\nassertion failed\n", stderr);
        signal(SIGABRT, SIG_DFL);
        abort();
    }
    if (how == "mismatch-then-crash") {
        report(Mismatched, "2, not 1");
        raise(SIGSEGV);
    }
    if (how == "hang") {
        if (!fork()) for (;;) pause();                     // and a partner of its own
        report(Mismatched, "odd");
        for (;;) pause();
    }
    if (how == "leave") puts("gave up");
    if (how == "talk") {                                   // more than a pipe holds
        for (int i = 0; i < 40000; i++) puts("a line of the driver's");
        report(Passed, "");
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) return behave(argv[1]);
    auto expectOutcome = [&](const char *how, bool passed, const char *reason) {
        Outcome outcome = runApart({argv[0], how}, how == std::string("hang") ? 1 : 20);
        if (outcome.passed == passed && outcome.reason == reason) return;
        printf("%s: %d \"%s\", not %d \"%s\"\n", how, outcome.passed, outcome.reason.c_str(), passed, reason);
        exit(1);
    };
    setenv("ASAN_OPTIONS", "handle_segv=0:handle_abort=0:detect_leaks=0", 1);
    expectOutcome("pass", true, "");
    expectOutcome("refuse", true, "not supported: no such unit");
    expectOutcome("fail", false, "3, not 4");
    expectOutcome("mismatches", false, "a; b; c; d; and 2 more");
    expectOutcome("crash", false, (std::string("crashed: ") + strsignal(SIGABRT) + ": assertion failed").c_str());
    expectOutcome("mismatch-then-crash", false, (std::string("2, not 1; crashed: ") + strsignal(SIGSEGV) + ": it says nothing").c_str());
    expectOutcome("leave", false, "ended without a result: gave up");
    expectOutcome("talk", true, "");
    time_t start = time(nullptr);
    expectOutcome("hang", false, "odd; no answer within 1 s");
    assert(time(nullptr) - start < 5);
    assert(!runApart({"/nonexistent"}, 1).passed);
}
