# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The boot manager runs under the Gunyah watchdog (32 s bite), and only MenuWait feeds it.

Every wait for input in the boot manager's code (the post-image of the UniXNU patch and the sources it links in) must
go through MenuWait, which feeds the watchdog before each wait, and no other call may block longer than a second.
Feeding anywhere else is a per-menu decision that one menu can get wrong: only the hand-off to a payload may feed.
A menu, submenu or dialog with its own wait loop, or its own feeding, would let a user who stays in it reset the tablet.
"""
import re
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCH = HERE.parent / "unixnu-boot-manager.patch"
LINKED = [HERE.parent / "ErhaiBootBridge.c", HERE.parent / "UiPicker.c"]
FUNCTION = re.compile(r"^(?:[A-Za-z_][\w ]*[ *])?(\w+) ?\((?!.*;\s*$)")
MAX_STALL_US = 1000000
FEEDERS = {"MenuWait", "UniXNUBootEntry"}


def post_image(patch):
    """Yield (file, line number, enclosing function, text) for each line a patch leaves in its new files."""
    path = number = function = None
    for line in patch.splitlines():
        if line.startswith("+++ "):
            path = line[6:]
        elif line.startswith("@@"):
            hunk = re.match(r"@@ -\S+ \+(\d+)(?:,\d+)? @@ ?(.*)", line)
            number = int(hunk.group(1))
            header = FUNCTION.match(hunk.group(2))
            function = header.group(1) if header else None
        elif number is not None and line[:1] in (" ", "+"):
            function = enclosing(line[1:], function)
            yield path, number, function, line[1:]
            number += 1


def enclosing(text, function):
    if text.startswith("}"):
        return None
    match = FUNCTION.match(text)
    return match.group(1) if match and not text.startswith("#") else function


def source_lines(path):
    function = None
    for number, text in enumerate(path.read_text().splitlines(), 1):
        function = enclosing(text, function)
        yield path.name, number, function, text


def boot_manager_lines(patch_text):
    yield from post_image(patch_text)
    for path in LINKED:
        yield from source_lines(path)


def violations(lines):
    lines = list(lines)
    found = []
    wait = [l for l in lines if l[2] == "MenuWait"]
    kick = [i for i, l in enumerate(wait) if l[3] == "  ErhaiMenuWatchdogKick ();"]
    waits = [i for i, l in enumerate(wait) if "WaitForEvent (" in l[3]]
    if not kick or not waits or kick[0] > waits[0]:
        found.append("MenuWait must feed the watchdog unconditionally before it waits")
    for path, number, function, text in lines:
        if re.search(r"\bWaitForEvent ?\(", text) and function != "MenuWait":
            found.append(f"{path}:{number}: {function or '?'} waits without MenuWait: {text.strip()}")
        if re.match(r"\s+ErhaiMenuWatchdogKick ?\(", text) and function not in FEEDERS:
            found.append(f"{path}:{number}: {function or '?'} feeds the watchdog outside MenuWait: {text.strip()}")
        stall = re.search(r"\bStall ?\(\s*([^)]*)\)", text)
        if stall and not (stall.group(1).isdigit() and int(stall.group(1)) <= MAX_STALL_US):
            found.append(f"{path}:{number}: {function or '?'} stalls without feeding the watchdog: {text.strip()}")
    return found


class MenuWatchdog(unittest.TestCase):
    def test_every_wait_feeds_the_watchdog(self):
        self.assertEqual(violations(boot_manager_lines(PATCH.read_text())), [])

    def test_rejects_a_menu_with_its_own_wait(self):
        own = PATCH.read_text().replace("MenuWait (EventCount, Events, &Signaled)",
                                        "gBS->WaitForEvent (EventCount, Events, &Signaled)", 1)
        self.assertEqual(len(violations(boot_manager_lines(own))), 1)

    def test_rejects_a_conditional_feed(self):
        gated = PATCH.read_text().replace("+  ErhaiMenuWatchdogKick ();\n+  return gBS->WaitForEvent",
                                          "+  if (Feed) {\n+    ErhaiMenuWatchdogKick ();\n+  }\n"
                                          "+  return gBS->WaitForEvent", 1)
        self.assertEqual(violations(boot_manager_lines(gated)),
                         ["MenuWait must feed the watchdog unconditionally before it waits"])


if __name__ == "__main__":
    unittest.main()
