#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/check-no-poll.py."""
from __future__ import annotations

from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "tools" / "checks" / "check-no-poll.py"


def load_mod():
    loader = SourceFileLoader("check_no_poll_mod", str(SCRIPT))
    spec = spec_from_loader(loader.name, loader)
    assert spec is not None
    mod = module_from_spec(spec)
    sys.modules[loader.name] = mod
    loader.exec_module(mod)
    return mod


class CheckNoPollTests(unittest.TestCase):
    def setUp(self):
        self.mod = load_mod()

    def test_flags_iosleep_in_for_while_do_loops(self):
        src = """
void a() {
    IOSleep(10); // outside loop: allowed
    for (int i = 0; i < 10; ++i) IOSleep(5);
    while (busy) {
        IOSleep(1);
    }
    do {
        IOSleep(200);
    } while (retry);
}
"""
        findings = self.mod.scan_text(src, "drivers/foo.cpp")
        unex = [f for f in findings if not f.exempt]
        self.assertEqual([f.rule for f in unex], ["iosleep-in-loop"] * 3)
        self.assertEqual([f.severity for f in unex], ["high", "high", "medium"])
        self.assertIn("for loop", unex[0].message)
        self.assertIn("while loop", unex[1].message)
        self.assertIn("do loop", unex[2].message)

    def test_flags_short_timers_and_ternaries(self):
        src = """
void timers() {
    t->setTimeoutMS(100);
    t->setTimeoutMS(50);
    t->setTimeoutUS(100000);
    t->setTimeoutUS(16667);
    clock_interval_to_deadline(250, kMillisecondScale, &dl);
    clock_interval_to_deadline(20u, kMillisecondScale, &dl);
    clock_interval_to_deadline(fast ? 1u : 10u, kMillisecondScale, &dl);
    clock_interval_to_deadline(fast ? 1u : 100u, kMillisecondScale, &dl);
    clock_interval_to_deadline(50000, kMicrosecondScale, &dl);
    clock_interval_to_deadline(1, kSecondScale, &dl);
}
"""
        findings = self.mod.scan_text(src, "drivers/t.cpp")
        lines = [f.line for f in findings if f.rule == "short-timer"]
        self.assertEqual(lines, [4, 6, 8, 9, 10, 11])

    def test_ignores_comments_and_strings(self):
        src = """
void ok() {
    // while (1) { IOSleep(1); }
    /* for (;;) { setTimeoutMS(10); } */
    const char *s = "while (1) IOSleep(1); setTimeoutMS(5);";
    (void)s;
}
"""
        self.assertEqual(self.mod.scan_text(src, "drivers/ok.cpp"), [])

    def test_exemption_same_line_prev_line_and_empty_reason(self):
        src = """
void ex() {
    while (a) IOSleep(1); // no-poll-exempt: one-time IRQ drain
    // no-poll-exempt: fallback when IRQ is unavailable
    while (b) IOSleep(1);
    while (c) IOSleep(1); /* no-poll-exempt: bounded handshake */
    while (d) IOSleep(1); // no-poll-exempt:
}
"""
        findings = self.mod.scan_text(src, "drivers/ex.cpp")
        self.assertEqual(len(findings), 4)
        self.assertEqual([f.exempt for f in findings], [True, True, True, False])
        self.assertEqual(findings[0].exempt_reason, "one-time IRQ drain")
        self.assertEqual(findings[1].exempt_reason, "fallback when IRQ is unavailable")
        self.assertEqual(findings[2].exempt_reason, "bounded handshake")

    def test_flags_variable_clock_interval_and_helpers_in_loop(self):
        src = """
void direct_var(uint32_t sleepUs) {
    uint64_t deadline = 0;
    for (;;) {
        clock_interval_to_deadline(sleepUs, kMicrosecondScale, &deadline);
        IOLockSleepDeadline(lock, &ev, deadline, THREAD_UNINT);
    }
}

void waitForTx(uint32_t sleepUs) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(sleepUs, kMicrosecondScale, &deadline);
    IOLockSleepDeadline(lock, &ev, deadline, THREAD_UNINT);
}

void worker() {
    while (running) {
        waitForTx(nextUs);
    }
}

void abs_deadline(uint64_t ticks) {
    uint64_t deadline = 0;
    while (busy) {
        clock_absolutetime_interval_to_deadline(ticks, &deadline);
    }
}
"""
        findings = self.mod.scan_text(src, "drivers/wifi.cpp")
        unex = [f for f in findings if not f.exempt]
        self.assertEqual([f.line for f in unex], [5, 6, 12, 13, 25])
        self.assertTrue(all(f.rule == "sleep-in-loop" for f in unex))
        self.assertTrue(all(f.severity == "high" for f in unex))
        self.assertIn("variable interval", unex[0].message)
        self.assertIn("waitForTx()", unex[2].message)
        self.assertIn("while loop at line 18", unex[2].message)
        self.assertIn("clock_absolutetime_interval_to_deadline", unex[4].message)

    def test_flags_iodelay_assert_wait_and_thread_block_in_loop(self):
        src = """
void poll_helpers(uint32_t us, uint64_t dl) {
    for (int i = 0; i < 10; ++i) {
        IODelay(us);
    }
    while (waiting) {
        assert_wait_timeout(&ev, THREAD_UNINT, 50, NSEC_PER_MSEC);
        thread_block(THREAD_CONTINUE_NULL);
    }
    do {
        assert_wait_deadline(&ev, THREAD_ABORTSAFE, dl);
        thread_block_parameter(cont, NULL);
    } while (retry);
    while (no_deadline) {
        thread_block(THREAD_CONTINUE_NULL);
    }
}
"""
        findings = self.mod.scan_text(src, "drivers/wait.cpp")
        unex = [f for f in findings if not f.exempt]
        # Line 15 standalone thread_block without deadline/timeout must NOT be flagged.
        self.assertEqual([f.line for f in unex], [4, 7, 8, 11, 12])
        self.assertTrue(all(f.rule == "sleep-in-loop" for f in unex))
        self.assertIn("IODelay(us)", unex[0].message)
        self.assertIn("variable interval", unex[0].message)
        self.assertIn("assert_wait_timeout", unex[1].message)
        self.assertIn("thread_block", unex[2].message)
        self.assertIn("assert_wait_deadline", unex[3].message)
        self.assertIn("thread_block_parameter", unex[4].message)

    def test_flags_rearming_variable_timers_in_callbacks_and_loops(self):
        src = """
void onTimer(uint32_t waitUs, uint32_t waitMs, uint64_t dl) {
    t->setTimeoutUS(waitUs);
    t->setTimeoutMS(waitMs);
    t->setTimeout(waitUs);
    thread_call_enter_delayed(call, dl);
    t->setTimeoutMS(250); // literal >= 100 ms outside loop: allowed
}

void inLoop(uint32_t waitUs) {
    for (;;) {
        t->setTimeoutUS(waitUs);
    }
}
"""
        findings = self.mod.scan_text(src, "drivers/timer.cpp")
        unex = [f for f in findings if not f.exempt]
        by_line = {f.line: f.rule for f in unex}
        self.assertEqual(
            by_line,
            {
                3: "variable-timer",
                4: "variable-timer",
                5: "variable-timer",
                6: "variable-timer",
                12: "sleep-in-loop",
            },
        )

    def test_loop_header_exemption_and_strict_mode(self):
        src = """
void exempted_loops(uint32_t us, uint64_t dl) {
    // no-poll-exempt: bounded hardware handshake
    for (int i = 0; i < 5; ++i) {
        IODelay(us);
        clock_interval_to_deadline(us, kMicrosecondScale, &dl);
        IOLockSleepDeadline(lock, &ev, dl, THREAD_UNINT);
    }
    while (busy) { // no-poll-exempt: bounded retry
        IOSleep(2);
    }
}
"""
        findings = self.mod.scan_text(src, "drivers/ex_loop.cpp")
        self.assertEqual(len(findings), 4)
        self.assertTrue(all(f.exempt for f in findings))
        self.assertEqual(findings[0].exempt_reason, "bounded hardware handshake")
        self.assertEqual(findings[3].exempt_reason, "bounded retry")

        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "drivers").mkdir()
            (repo / "drivers" / "ok.cpp").write_text(src, encoding="utf-8")
            r = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--root", str(repo), "--strict", "--json"],
                capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            data = json.loads(r.stdout)
            self.assertEqual(data["counts"]["unexempted"], 0)
            self.assertEqual(data["counts"]["exempted"], 4)

    def test_cli_info_strict_diff_and_test_exclusion(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            (repo / "drivers" / "tests").mkdir(parents=True)
            clean = repo / "drivers" / "a.cpp"
            clean.write_text("void f() { while (x) IOSleep(100); // no-poll-exempt: ok\n}\n", encoding="utf-8")
            test_file = repo / "drivers" / "tests" / "fake_host.cpp"
            test_file.write_text("void g() { while (x) IOSleep(1); }\n", encoding="utf-8")

            subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
            subprocess.run(["git", "config", "user.email", "t@example.invalid"], cwd=repo, check=True)
            subprocess.run(["git", "add", "."], cwd=repo, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "init"], cwd=repo, check=True)

            # Strict passes when only exempted + tests exist.
            r_ok = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--root", str(repo), "--strict", "--json"],
                capture_output=True, text=True,
            )
            self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)
            data = json.loads(r_ok.stdout)
            self.assertEqual(data["counts"]["unexempted"], 0)
            self.assertEqual(data["counts"]["exempted"], 1)

            # --include-tests catches fake_host.cpp.
            r_inc = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--root", str(repo), "--strict", "--include-tests"],
                capture_output=True, text=True,
            )
            self.assertEqual(r_inc.returncode, 1)

            # Add an unexempted poll in a new line; --diff HEAD fails, --info passes.
            clean.write_text(
                "void f() { while (x) IOSleep(100); // no-poll-exempt: ok\n"
                "  for (int i = 0; i < 3; ++i) IOSleep(1);\n}\n",
                encoding="utf-8",
            )
            r_info = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--root", str(repo), "--info"],
                capture_output=True, text=True,
            )
            self.assertEqual(r_info.returncode, 0)
            r_diff = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--root", str(repo), "--diff", "HEAD"],
                capture_output=True, text=True,
            )
            self.assertEqual(r_diff.returncode, 1)
            self.assertIn("drivers/a.cpp:2: iosleep-in-loop", r_diff.stdout)


if __name__ == "__main__":
    unittest.main()
