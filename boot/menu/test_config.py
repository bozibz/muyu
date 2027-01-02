#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for boot/menu unixnu.toml generation and updates."""
from pathlib import Path
import sys
import tempfile
import tomllib
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO))

from boot.menu import (  # noqa: E402
    DEFAULT_FALLBACK_TIMEOUT,
    DEFAULT_MULTI_TIMEOUT,
    LAYOUTS,
    LinuxEntry,
    MacosEntry,
    generate_unixnu_toml,
    parse_unixnu_toml,
    set_default_system,
)
from boot.menu.config import main as cli_main  # noqa: E402


class MenuConfigTests(unittest.TestCase):
    def test_single_os_hides_menu_by_default(self):
        text = generate_unixnu_toml(LAYOUTS["macos"])
        doc = tomllib.loads(text)
        self.assertEqual(doc["version"], 1)
        self.assertEqual(doc["boot"]["default"], "macos")
        self.assertEqual(doc["boot"]["timeout"], 0)
        self.assertEqual(doc["boot"]["fallback_timeout"], DEFAULT_FALLBACK_TIMEOUT)
        self.assertEqual(doc["ui"]["title"], "Xiaomi Pad 7 Pro")
        ids = [e["id"] for e in doc["entry"]]
        self.assertEqual(ids, ["macos", "reset", "shutdown", "fastboot"])
        mac = doc["entry"][0]
        self.assertEqual(mac["type"], "xnu")
        self.assertEqual(mac["path"], "/EFI/DARWIN/BOOT.BIN")

    def test_all_four_installer_layouts(self):
        expected = {
            "macos": (["macos", "reset", "shutdown", "fastboot"], 0, False),
            "android-macos": (["macos", "android", "reset", "shutdown", "fastboot"], DEFAULT_MULTI_TIMEOUT, False),
            "linux-macos": (["macos", "linux", "reset", "shutdown", "fastboot"], DEFAULT_MULTI_TIMEOUT, True),
            "android-linux-macos": (
                ["macos", "linux", "android", "reset", "shutdown", "fastboot"],
                DEFAULT_MULTI_TIMEOUT,
                True,
            ),
        }
        for layout_name, (want_ids, want_timeout, has_linux) in expected.items():
            text = generate_unixnu_toml(LAYOUTS[layout_name])
            doc = tomllib.loads(text)
            self.assertEqual([e["id"] for e in doc["entry"]], want_ids)
            self.assertEqual(doc["boot"]["timeout"], want_timeout)
            self.assertEqual(doc["boot"]["default"], "macos")
            if has_linux:
                self.assertEqual(doc["driver"], [{"path": "/EFI/UniXNU/Ext4Dxe.efi", "connect": True}])
                linux = next(e for e in doc["entry"] if e["id"] == "linux")
                self.assertEqual(linux["volume"], "linux_rootfs")
                self.assertEqual(linux["path"], "/boot/muyu/vmlinuz")
                self.assertEqual(linux["initrd"], "/boot/muyu/initrd.img")
                self.assertEqual(linux["dtb"], "/boot/muyu/dtb")
                self.assertEqual(linux["args_file"], "/boot/muyu/cmdline")
            else:
                self.assertNotIn("driver", doc)

    def test_multi_os_mac_style_zero_timeout_and_android_action(self):
        text = generate_unixnu_toml(
            ("android", "macos", "linux"),
            default="linux",
            timeout=0,
            linux=LinuxEntry(
                title="Ubuntu 24.04",
                path="/EFI/LINUX/Image",
                initrd="/EFI/LINUX/initrd.img",
                dtb="/EFI/LINUX/sm8635-muyu.dtb",
                args="root=PARTLABEL=linux_rootfs rw quiet",
            ),
        )
        parsed = parse_unixnu_toml(text)
        self.assertEqual(parsed["systems"], ("macos", "linux", "android"))
        self.assertEqual(parsed["default"], "linux")
        self.assertEqual(parsed["timeout"], 0)
        by_id = {e["id"]: e for e in parsed["entries"]}
        self.assertEqual(by_id["android"], {
            "id": "android",
            "title": "Android",
            "type": "action",
            "action": "android",
        })
        self.assertEqual(by_id["linux"]["args"], "root=PARTLABEL=linux_rootfs rw quiet")
        self.assertEqual(by_id["linux"]["dtb"], "/EFI/LINUX/sm8635-muyu.dtb")

    def test_set_default_preserves_comments_drivers_and_custom_fields(self):
        initial = (
            generate_unixnu_toml(
                LAYOUTS["android-linux-macos"],
                macos=MacosEntry(path="/EFI/DARWIN/BOOT.BIN", args="-v"),
                linux=LinuxEntry(args="console=tty0"),
            )
            + "# operator note preserved across default switches\n"
        )
        initial = initial.replace('default = "macos"', 'default = "macos" # initial default', 1)
        updated = set_default_system(initial, "android")
        self.assertIn("# operator note preserved across default switches\n", updated)
        self.assertIn('default = "android" # initial default', updated)
        parsed = parse_unixnu_toml(updated)
        self.assertEqual(parsed["default"], "android")
        self.assertEqual(parsed["timeout"], DEFAULT_MULTI_TIMEOUT)
        doc = tomllib.loads(updated)
        self.assertEqual(doc["driver"], [{"path": "/EFI/UniXNU/Ext4Dxe.efi", "connect": True}])
        by_id = {e["id"]: e for e in parsed["entries"]}
        self.assertEqual(by_id["macos"]["args"], "-v")
        self.assertEqual(by_id["linux"]["args"], "console=tty0")

        macos_only = generate_unixnu_toml(LAYOUTS["macos"])
        with self.assertRaises(ValueError):
            set_default_system(macos_only, "linux")
        with self.assertRaises(ValueError):
            set_default_system(macos_only, "fastboot")

    def test_validation_errors(self):
        with self.assertRaises(ValueError):
            generate_unixnu_toml(())
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("windows",))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos", "macos"))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), default="android")
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), macos=MacosEntry(path="relative/BOOT.BIN"))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("linux",), linux=LinuxEntry(dtb="firmware"))
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), timeout=-2)
        with self.assertRaises(ValueError):
            generate_unixnu_toml(("macos",), fallback_timeout=0)

        custom_fb = parse_unixnu_toml(generate_unixnu_toml(("macos",), fallback_timeout=20))
        self.assertEqual(custom_fb["fallback_timeout"], 20)

    def test_cli_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = Path(tmp) / "unixnu.toml"
            self.assertEqual(cli_main(["generate", "--layout", "android-macos", "-o", str(cfg)]), 0)
            self.assertEqual(parse_unixnu_toml(cfg.read_text())["default"], "macos")
            self.assertEqual(cli_main(["default", str(cfg), "android"]), 0)
            self.assertEqual(parse_unixnu_toml(cfg.read_text())["default"], "android")

    def test_write_atomic_unlinks_temp_on_error(self):
        from unittest import mock

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cfg = root / "unixnu.toml"
            self.assertEqual(cli_main(["generate", "--layout", "android-macos", "-o", str(cfg)]), 0)
            original = cfg.read_text(encoding="utf-8")

            with mock.patch.object(Path, "replace", side_effect=OSError("rename failed")):
                with self.assertRaisesRegex(OSError, "rename failed"):
                    cli_main(["default", str(cfg), "android"])
            self.assertEqual(cfg.read_text(encoding="utf-8"), original)
            self.assertEqual(sorted(p.name for p in root.iterdir()), ["unixnu.toml"])

            real_ntf = tempfile.NamedTemporaryFile

            class FailingWriter:
                def __init__(self, inner):
                    self._inner = inner
                    self.name = inner.name

                def __enter__(self):
                    self._inner.__enter__()
                    return self

                def __exit__(self, *args):
                    return self._inner.__exit__(*args)

                def write(self, _data):
                    raise OSError("disk full")

            with mock.patch.object(
                tempfile,
                "NamedTemporaryFile",
                side_effect=lambda *a, **kw: FailingWriter(real_ntf(*a, **kw)),
            ):
                with self.assertRaisesRegex(OSError, "disk full"):
                    cli_main(["default", str(cfg), "android"])
            self.assertEqual(cfg.read_text(encoding="utf-8"), original)
            self.assertEqual(sorted(p.name for p in root.iterdir()), ["unixnu.toml"])


if __name__ == "__main__":
    unittest.main()
