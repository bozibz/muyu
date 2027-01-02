# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for image/macos_release.py release identity and root_code_sha256 verifier."""
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'image'))
import macos_release


class MacosReleaseTest(unittest.TestCase):
    def setUp(self):
        self.sample_records = [
            {'path': '/image/OS/usr/lib/dyld', 'cpu': 0x100000c, 'subtype': 2, 'cdhash': 'aa' * 20},
            {'path': '/image/SystemOS/System/Library/dyld/cache', 'cpu': 0x100000c, 'subtype': 2, 'cdhash': 'bb' * 20},
            {'path': '/image/Data/Applications/Custom.app/MacOS/Custom', 'cpu': 0x100000c, 'subtype': 0, 'cdhash': 'cc' * 20},
            {'path': '/image/Project/usr/local/bin/tool', 'cpu': 0x100000c, 'subtype': 0, 'cdhash': 'dd' * 20},
        ]

    def test_system_code_excludes_data_and_project_and_is_order_independent(self):
        h1 = macos_release.system_code(self.sample_records)
        h2 = macos_release.system_code(list(reversed(self.sample_records)))
        self.assertEqual(h1, h2)
        self.assertEqual(len(h1), 64)

        # Adding or mutating Data/Project records does not alter system_code.
        extra_data = [
            *self.sample_records,
            {'path': '/image/Data/Applications/Extra.app/MacOS/Extra', 'cpu': 0x100000c, 'subtype': 0, 'cdhash': 'ee' * 20},
            {'path': '/image/Project/Library/Tool', 'cpu': 0x100000c, 'subtype': 0, 'cdhash': 'ff' * 20},
        ]
        self.assertEqual(macos_release.system_code(extra_data), h1)

        # Mutating a system record changes system_code.
        mutated = [dict(r) for r in self.sample_records]
        mutated[0]['cdhash'] = '11' * 20
        self.assertNotEqual(macos_release.system_code(mutated), h1)

    def test_current_muyu_pins_do_not_break_without_macos_system_pin(self):
        rel = macos_release.release()
        self.assertEqual(rel['build'], '26C5035r')
        self.assertEqual(rel['macos'], '27.3 (26C5035r)')
        self.assertIsNone(rel['root_code_sha256'])

        # Without a pin, check_release returns the computed digest unless require_pin=True.
        computed = macos_release.check_release(self.sample_records)
        self.assertEqual(computed, macos_release.system_code(self.sample_records))
        with self.assertRaisesRegex(ValueError, 'no \\[macos_system\\]\\.root_code_sha256 pin'):
            macos_release.check_release(self.sample_records, require_pin=True)

        # Explicit expected digest works and detects mismatch.
        self.assertEqual(macos_release.check_release(self.sample_records, expected=computed), computed)
        with self.assertRaisesRegex(ValueError, 'root_code_sha256'):
            macos_release.check_release(self.sample_records, expected='00' * 32)

    def test_pinned_26c91_release_and_version_record(self):
        expected_code = macos_release.system_code(self.sample_records)
        with tempfile.TemporaryDirectory() as tmp:
            pins = Path(tmp)
            (pins / 'kernel-build.lock.toml').write_text(
                '[desktop_collection]\n'
                'build = "26C91"\n'
                '\n'
                '[macos_system]\n'
                f'root_code_sha256 = "{expected_code}"\n',
                encoding='utf-8',
            )
            (pins / 'apple.lock.toml').write_text(
                '[source."26C91"]\n'
                'product = "macOS 27.3.1"\n',
                encoding='utf-8',
            )
            rel = macos_release.release(pins)
            self.assertEqual(rel['build'], '26C91')
            self.assertEqual(rel['macos'], '27.3.1 (26C91)')
            self.assertEqual(rel['root_code_sha256'], expected_code)

            self.assertEqual(macos_release.check_release(self.sample_records, pins, require_pin=True), expected_code)

            bad = [dict(r) for r in self.sample_records]
            bad[1]['cdhash'] = '99' * 20
            with self.assertRaisesRegex(ValueError, '27.3.1 \\(26C91\\)'):
                macos_release.check_release(bad, pins)

            vr_no_proj = macos_release.version_record('1.0.0', self.sample_records, 1 << 30, pins_dir=pins)
            self.assertEqual(
                vr_no_proj,
                {
                    'version': '1.0.0',
                    'macos': '27.3.1 (26C91)',
                    'disk_bytes': 1 << 30,
                    'root_code_sha256': expected_code,
                },
            )
            proj_bytes = b'project-overlay-image'
            vr_proj = macos_release.version_record('1.0.0', self.sample_records, 1 << 30, proj_bytes, pins_dir=pins)
            self.assertEqual(vr_proj['project_sha256'], hashlib.sha256(proj_bytes).hexdigest())


if __name__ == '__main__':
    unittest.main()
