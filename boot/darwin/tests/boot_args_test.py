#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for 12 GB memory budget defaults and boot-arg assembly."""
from pathlib import Path
import plistlib
import runpy
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[3]


class BootArgsBudgetTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build_mod = runpy.run_path(str(ROOT / "tools/build"))
        cls.kc_mod = runpy.run_path(str(ROOT / "tools/boot/boot-build-kc.py"))
        cls.check_mod = runpy.run_path(str(ROOT / "tools/checks/check-boot-args.py"))
        sys.path.insert(0, str(ROOT / "boot/adt"))
        from unixnu.devicetree import typed_properties
        cls.typed_properties = staticmethod(typed_properties)

    def test_vm_compression_limit_matches_2_5_gib_16k_default_and_4k_baseline(self):
        limit_4k = self.build_mod["VM_COMPRESSION_LIMIT_4K"]
        limit_16k = self.build_mod["VM_COMPRESSION_LIMIT_16K"]
        self.assertEqual(limit_4k, 655360)
        self.assertEqual(limit_4k * 4096, 5 * 512 * 1024 * 1024)  # 2.5 GiB at 4 KiB pages
        self.assertEqual(limit_16k, 163840)
        self.assertEqual(limit_16k * 16384, 5 * 512 * 1024 * 1024)  # 2.5 GiB at 16 KiB pages
        kc_tokens = self.kc_mod["BASE_ARGS"].split()
        self.assertIn(f"vm_compression_limit={limit_16k}", kc_tokens)

    def test_daily_quiet_fits_command_line_and_allows_display_overrides(self):
        build = self.build_mod["build_boot_args"]
        options = dict(profile="daily", seeded=True, persistent=True, project_image=True,
                       boot_recipe=ROOT / "boards/muyu/profiles/daily-quiet.plist")
        args = build(0xA7000000, 0x100000, **options)
        self.assertEqual(self.kc_mod["split_boot_args"](args), (args.encode("ascii"), None))
        for token in ("piano-sleep-pdc=1", "piano-sleep-state=5", "muyu-gpu-turnip=1",
                      "piano-wifi-iova=1", "data-persist=2"):
            self.assertIn(token, args.split())
        self.assertIn("muyu-x4-isolate=1", args.split())
        rollback = build(0xA7000000, 0x100000, boot_args=("muyu-x4-isolate=0",), **options)
        self.assertIn("muyu-x4-isolate=0", rollback.split())
        self.assertNotIn("muyu-x4-isolate=1", rollback.split())
        self.assertNotIn("muyu-x4-isolate=", build(0xA7000000, 0x100000, seeded=True))
        overrides = ("native-gop-display-builtin=0", "native-gop-display-120=0",
                     "piano-dpu=1", "piano-dpu-flip=1")
        changed = build(0xA7000000, 0x100000, boot_args=overrides, **options)
        for token in overrides:
            self.assertNotIn(token.split("=")[0] + "=", args)
            self.assertIn(token, changed.split())
        self.assertEqual(self.check_mod["duplicate_keys"](changed), [])

    def test_sleep_trial_is_volatile_and_does_not_require_vote_diagnostics(self):
        recipe = self.build_mod["load_boot_recipe"](ROOT / "boards/muyu/profiles/sleep-trial.plist")
        self.assertEqual(recipe["reset_after"], 0)
        options = dict(profile="daily", seeded=True, persistent=False, project_image=True,
                       reset_after=recipe["reset_after"], boot_recipe=recipe)
        build = self.build_mod["build_boot_args"]
        args = build(0xA7000000, 0x100000, **options)
        head, tail = self.kc_mod["split_boot_args"](args)
        self.assertIsNone(tail)
        self.assertLessEqual(len(head), self.kc_mod["PROJECT_IMAGE_HEAD_CAP"])
        self.assertEqual(self.check_mod["duplicate_keys"](args), [])
        for flag in ("data-persist=0", "native-ufs-esp=0", "piano-nvram-log=0", "piano-sleep-max=60",
                     "piano-sleep-test-light=1", "piano-sleep-state=5", "piano-sleep-pd=1", "piano-sleep-pdc=1",
                     "piano-sleep-rpmh-flush=1", "piano-sleep-bcm-all=1", "piano-sleep-mmcx-release=1",
                     "muyu-sleep-a1noc=1", "muyu-gpu-rscc=1", "muyu-sde-mode2=1", "piano-video-vt=0"):
            self.assertIn(flag, args.split())
        for prefix in ("muyu-rpmh-sn2=", "muyu-ddr-mon=", "piano-sleep-vx=", "muyu-rpmh-trace=",
                       "piano-reset-after=", "native-ufs-gdsc-sleep=", "muyu-adsp-sleepstate="):
            self.assertNotIn(prefix, args)
        disabled = build(0xA7000000, 0x100000, **options, boot_args=("muyu-sleep-a1noc=0",))
        self.assertIn("muyu-sleep-a1noc=0", disabled.split())
        self.assertNotIn("muyu-sleep-a1noc=1", disabled.split())
        self.assertNotIn("muyu-standby-gauge=", args)
        measured = build(0xA7000000, 0x100000, **options,
                         boot_args=("piano-sleep-max=1800", "muyu-standby-gauge=1"))
        self.assertEqual(self.check_mod["duplicate_keys"](measured), [])
        self.assertEqual(set(measured.split()) - set(args.split()),
                         {"piano-sleep-max=1800", "muyu-standby-gauge=1"})
        self.assertEqual(set(args.split()) - set(measured.split()), {"piano-sleep-max=60"})
        self.assertEqual(self.kc_mod["split_boot_args"](measured), (measured.encode("ascii"), None))

    def test_seeded_and_unseeded_defaults(self):
        build_boot_args = self.build_mod["build_boot_args"]
        unseeded = build_boot_args(0xA7000000, 0x100000, reset_after=60, seeded=False).split()
        self.assertIn("vm_compression_limit=163840", unseeded)
        self.assertIn("piano-reset-after=60", unseeded)
        self.assertNotIn("piano-wifi-iova=1", unseeded)

        seeded = build_boot_args(0xA7000000, 0x100000, reset_after=600, persistent=False, seeded=True).split()
        for expected in (
            "vm_compressor=4",
            "vm_compressor_validation=0",
            "data-persist=0",
            "data-volatile-mib=3072",
            "data-volatile-reserve-mib=512",
            "piano-reset-after=600",
            "piano-dpu=2",
            "piano-dpu-flip=4",
            "piano-wifi-iova=1",
        ):
            self.assertIn(expected, seeded)
        self.assertFalse(any(t.startswith("piano-dpu-ubwc=") for t in seeded))
        self.assertFalse(any(t.startswith("piano-dpu-cursor=") for t in seeded))

        persistent = build_boot_args(0xA7000000, 0x100000, reset_after=0, persistent=True, seeded=True).split()
        self.assertIn("data-persist=2", persistent)
        self.assertIn("data-store-flatten=1", persistent)
        self.assertFalse(any(t.startswith("piano-reset-after=") for t in persistent))

    def test_explicit_boot_arg_overrides_defaults(self):
        build_boot_args = self.build_mod["build_boot_args"]
        args = build_boot_args(
            0xA7000000,
            0x100000,
            reset_after=600,
            seeded=True,
            boot_args=[
                "vm_compression_limit=524288",
                "piano-dpu-flip=1",
                "piano-dpu-cursor=1",
                "piano-wifi-iova=0",
                "piano-reset-after=1200",
                "muyu-cpufreq=80",
            ],
        )
        tokens = args.split()
        self.assertEqual([t for t in tokens if t.startswith("vm_compression_limit=")], ["vm_compression_limit=524288"])
        self.assertEqual([t for t in tokens if t.startswith("piano-dpu-flip=")], ["piano-dpu-flip=1"])
        self.assertEqual([t for t in tokens if t.startswith("piano-dpu-cursor=")], ["piano-dpu-cursor=1"])
        self.assertEqual([t for t in tokens if t.startswith("piano-wifi-iova=")], ["piano-wifi-iova=0"])
        self.assertEqual([t for t in tokens if t.startswith("piano-reset-after=")], ["piano-reset-after=1200"])
        self.assertIn("muyu-cpufreq=80", tokens)

    def test_merge_boot_args_deduplicates_base_and_extra(self):
        merge_boot_args = self.build_mod["merge_boot_args"]
        merged = merge_boot_args(
            "-v ca-metal-stats=1 piano-dpu=2 ca-metal-stats=0 piano-dpu=1",
            ["ca-metal-stats=1", "sheng-gpu-timeline=1", "sheng-gpu-timeline=1"],
        )
        self.assertEqual(merged, "-v ca-metal-stats=1 piano-dpu=1 sheng-gpu-timeline=1")
        self.assertEqual(self.check_mod["duplicate_keys"](merged), [])

    def test_window_c_boot_args_deduplicated_and_within_caps(self):
        build_boot_args = self.build_mod["build_boot_args"]
        split_boot_args = self.kc_mod["split_boot_args"]
        head_cap = self.kc_mod["COMMAND_LINE_HEAD_CAP"] - 1
        userland_prefixes = self.kc_mod["USERLAND_BOOT_PREFIXES"]
        tail_only_prefixes = self.kc_mod["TAIL_ONLY_BOOT_PREFIXES"]
        duplicate_keys = self.check_mod["duplicate_keys"]
        extra = [
            "piano-dpu-cursor-diagnostics=0",
            "piano-dpu-smmu=3",
            "piano-dpu-clean-skip=1",
            "piano-dpu-clean-threads=2",
            "native-gop-display-flip-lossless=1",
            "piano-wifi=8",
            "piano-wifi-country=CN",
            "piano-wifi-cal=1",
            "piano-wifi-qmi-stock=1",
            "piano-wifi-wmiinit-ext=16",
            "piano-wifi-l6pre=9892799",
            "piano-wifi-l6rxsel=2",
            "piano-wifi-rxhash=2",
            "piano-wifi-rxhash-postvdev=1",
            "piano-wifi-l7=7999",
            "piano-wifi-defer=3",
            "piano-wifi-apple80211=1",
            "piano-wifi-sheng=511",
            "piano-wifi-native-boot=1",
            "piano-wifi-phy=3",
            "piano-wifi-boot-on=1",
            "sheng-gpu-timeline=1",
            "ca-metal-stats=1",
            "ca-metal-stats=1",
        ]
        for persistent, reset_after in ((False, 600), (True, 0)):
            with self.subTest(persistent=persistent, reset_after=reset_after):
                line = build_boot_args(
                    0xA7000000,
                    0x100000,
                    reset_after=reset_after,
                    persistent=persistent,
                    seeded=True,
                    boot_args=extra,
                )
                self.assertEqual(duplicate_keys(line), [])
                self.assertEqual(line.split().count("ca-metal-stats=1"), 1)
                head, tail = split_boot_args(line)
                merged = len(head) + (1 + len(tail) if tail else 0)
                self.assertLessEqual(len(head), head_cap)
                self.assertLessEqual(len(head), 780)
                self.assertLessEqual(merged, 4095)
                head_tokens = head.decode("ascii").split()
                tail_tokens = (tail or "").split()
                self.assertEqual(duplicate_keys(" ".join(head_tokens + tail_tokens)), [])
                for tok in line.split():
                    if tok.startswith(userland_prefixes):
                        self.assertIn(tok, head_tokens)
                    elif tok.startswith(tail_only_prefixes):
                        self.assertNotIn(tok, head_tokens)
                        self.assertIn(tok, tail_tokens)

    def test_page_profile_boot_args(self):
        build_boot_args = self.build_mod["build_boot_args"]
        self.assertEqual(self.build_mod["VM_COMPRESSION_LIMIT_16K"], 163840)
        self.assertEqual(self.build_mod["VM_COMPRESSION_LIMIT_16K"] * 16384, 5 * 512 * 1024 * 1024)
        default_line = build_boot_args(0xA7000000, 0x100000, reset_after=600, seeded=True)
        line_16k = build_boot_args(0xA7000000, 0x100000, reset_after=600, seeded=True, page_profile="mixed16k")
        line_4k = build_boot_args(0xA7000000, 0x100000, reset_after=600, seeded=True, page_profile="4k")
        self.assertEqual(default_line, line_16k)
        self.assertEqual(default_line, line_4k)
        self.assertIn("vm_compressor=4", line_4k.split())
        self.assertIn("vm_compressor_validation=0", line_4k.split())
        unseeded_4k = build_boot_args(0xA7000000, 0x100000, reset_after=600, seeded=False, page_profile="4k")
        unseeded_16k = build_boot_args(0xA7000000, 0x100000, reset_after=600, seeded=False, page_profile="mixed16k")
        self.assertIn("vm_compression_limit=655360", unseeded_4k.split())
        self.assertIn("vm_compression_limit=163840", unseeded_16k.split())
        override_16k = build_boot_args(
            0xA7000000, 0x100000, reset_after=600, seeded=True,
            page_profile="mixed16k", boot_args=["vm_compression_limit=393216"],
        )
        self.assertEqual(
            [t for t in override_16k.split() if t.startswith("vm_compression_limit=")],
            ["vm_compression_limit=393216"],
        )
        with self.assertRaises(ValueError):
            build_boot_args(0xA7000000, 0x100000, page_profile="invalid")

    def test_check_boot_args_duplicate_key_detection(self):
        duplicate_keys = self.check_mod["duplicate_keys"]
        self.assertEqual(duplicate_keys("-v ca-metal-stats=1 sheng-gpu-timeline=1"), [])
        self.assertEqual(
            duplicate_keys("-v ca-metal-stats=1 piano-dpu-ubwc=2 ca-metal-stats=1 piano-dpu-ubwc=0"),
            ["ca-metal-stats", "piano-dpu-ubwc"],
        )

    def test_split_boot_args_keeps_priority_tokens_in_head(self):
        build_boot_args = self.build_mod["build_boot_args"]
        split_boot_args = self.kc_mod["split_boot_args"]
        long_args = build_boot_args(
            0xA7000000,
            0x100000,
            reset_after=1200,
            seeded=True,
            boot_args=[f"extra-diag-{i}=1" for i in range(60)],
        )
        head, tail = split_boot_args(long_args)
        self.assertLess(len(head), self.kc_mod["COMMAND_LINE_HEAD_CAP"])
        self.assertIsNotNone(tail)
        head_tokens = head.decode("ascii").split()
        for required in ("sheng-smp=1", "native-ufs-root=1", "data-persist=0"):
            self.assertIn(required, head_tokens)

    def test_board_adt_defaults_cap_maxvnodes(self):
        board = tomllib.loads((ROOT / "boards/muyu/board.toml").read_text())
        defaults = board["adt"]["defaults"]
        self.assertEqual(defaults["u32"]["kern.maxvnodes"], 98304)
        props = dict(self.typed_properties(defaults))
        self.assertEqual(props["kern.maxvnodes"], struct.pack("<I", 98304))

    def test_golden_boot_recipe_preserves_defaults_and_thermal_performance(self):
        recipe = self.build_mod["load_boot_recipe"]("golden")
        assembled = self.build_mod["build_boot_args"](
            0xA7000000,
            0x100000,
            reset_after=recipe["reset_after"],
            persistent=True,
            seeded=True,
            project_image=True,
            boot_recipe=recipe,
        ).split()
        self.assertIn("muyu-thermal-performance=1", assembled)
        self.assertFalse(any(t.startswith("piano-dpu-smmu=") for t in assembled))
        self.assertFalse(any(t.startswith("piano-dpu-cursor=") for t in assembled))
        self.assertFalse(any(t.startswith("piano-dpu-ubwc=") for t in assembled))
        self.assertFalse(any(t.startswith("piano-reset-after=") for t in assembled))
        self.assertEqual(self.check_mod["duplicate_keys"](" ".join(assembled)), [])

        overridden = self.build_mod["build_boot_args"](
            0xA7000000,
            0x100000,
            reset_after=recipe["reset_after"],
            persistent=True,
            seeded=True,
            project_image=True,
            boot_recipe=recipe,
            boot_args=["muyu-cpufreq=80"],
        ).split()
        self.assertIn("muyu-cpufreq=80", overridden)
        self.assertNotIn("muyu-cpufreq=65", overridden)

    def test_nvram_delete_boot_args_keys_validate(self):
        validate = ROOT / "tools/muyu-validate"
        apple_guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
        doc = {
            "NVRAM": {
                "Delete": {
                    apple_guid: [
                        "boot-args:-v",
                        "boot-args:vm_compression_limit",
                        "boot-args:ca-metal-stats",
                        "boot-args:piano-dpu-cadence",
                    ],
                },
                "Add": {
                    apple_guid: {
                        "boot-args": "-v vm_compression_limit=655360",
                    },
                },
            },
        }
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "config.plist"
            path.write_bytes(plistlib.dumps(doc))
            proc = subprocess.run(
                [sys.executable, "-B", str(validate), str(path)],
                capture_output=True, text=True,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS", proc.stdout)

        # Negative: empty string in NVRAM.Delete array is rejected.
        bad_doc = {"NVRAM": {"Delete": {apple_guid: [""]}}}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad.plist"
            path.write_bytes(plistlib.dumps(bad_doc))
            proc = subprocess.run(
                [sys.executable, "-B", str(validate), str(path)],
                capture_output=True, text=True,
            )
            self.assertNotEqual(proc.returncode, 0)


if __name__ == "__main__":
    unittest.main()
