# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for image/seed_settings.py disabled-jobs policy and static wallpaper."""
from pathlib import Path
import plistlib
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'image'))
import seed_settings as seed


class SeedSettingsTest(unittest.TestCase):
    def test_disabled_jobs_policy(self):
        # Spotlight (campo) and Applications must NOT be disabled.
        self.assertNotIn('com.apple.campo', seed.DESKTOP_DISABLED)
        self.assertNotIn('com.apple.campo', seed.USER_DISABLED)
        # Unnecessary msrpc entries removed in erhai 0.14.0.
        for job in seed.DESKTOP_DISABLED:
            self.assertFalse(job.startswith('com.apple.msrpc.'), job)
        # Core harmful daemons stay disabled (AppSSODaemon SIGABRTs on macOS 27.3 and deadlocks Safari/CFNetwork;
        # cryptexd SIGABRTs every 10 s in _codex_init on legacy SystemOS union without a Preboot APFS volume).
        for required in (
            'com.apple.watchdogd',
            'com.apple.mobileactivationd',
            'com.apple.prngseedd',
            'com.apple.security.xprotectd',
            'com.apple.endpointsecurity.endpointsecurityd',
            'com.apple.security.cryptexd',
            'com.apple.modelcatalogd',
            'com.apple.AppSSODaemon',
        ):
            self.assertIn(required, seed.DESKTOP_DISABLED)
        self.assertIn('com.apple.security.cryptexd', seed.OFFLINE_SERVICES)
        # Per-user Apple Intelligence model downloader stays disabled.
        self.assertIn('com.apple.ModelCatalogAgent', seed.USER_DISABLED)

    def test_static_wallpaper_and_user_overrides(self):
        out = {
            path: data
            for path, data, *_ in seed.files(
                {'user': 'muyu', 'password': 'secret', 'auto_login': True},
                {},
            )
        }
        # System overrides include modelcatalogd and cryptexd, and exclude campo.
        sys_disabled = plistlib.loads(out[seed.DISABLED])
        self.assertTrue(sys_disabled['com.apple.modelcatalogd'])
        self.assertTrue(sys_disabled['com.apple.security.cryptexd'])
        self.assertNotIn('com.apple.campo', sys_disabled)

        # User overrides disable ModelCatalogAgent only.
        user_disabled_path = f'{seed.DISABLED_DIR}/disabled.501.plist'
        self.assertIn(user_disabled_path, out)
        user_disabled = plistlib.loads(out[user_disabled_path])
        self.assertTrue(user_disabled['com.apple.ModelCatalogAgent'])
        self.assertNotIn('com.apple.campo', user_disabled)

        # Static Mac Blue wallpaper index written to both template and user home.
        for wp_path in (
            f'{seed.TEMPLATE}/Non_localized/{seed.WALLPAPER_INDEX}',
            f'Users/muyu/{seed.WALLPAPER_INDEX}',
        ):
            self.assertIn(wp_path, out)
            idx = plistlib.loads(out[wp_path])
            choice = idx['AllSpacesAndDisplays']['Desktop']['Content']['Choices'][0]
            self.assertEqual(choice['Provider'], 'com.apple.wallpaper.choice.image')
            self.assertEqual(choice['Files'][0]['relative'], seed.WALLPAPER)
            cfg = plistlib.loads(choice['Configuration'])
            self.assertEqual(cfg['type'], 'imageFile')
            self.assertEqual(cfg['url']['relative'], seed.WALLPAPER)

    def test_display_options_and_accessibility_merge(self):
        # Display options without user are rejected.
        for opt in seed.DISPLAY_OPTIONS:
            with self.assertRaisesRegex(ValueError, 'desktop options require a user'):
                list(seed.files({opt: True}, {}))

        # Both reduce_transparency and reduce_motion emitted into com.apple.universalaccess.plist.
        out = {
            path: data
            for path, data, *_ in seed.files(
                {'user': 'alice', 'password': 'secret', 'reduce_transparency': True, 'reduce_motion': True},
                {},
            )
        }
        ua_path = 'Users/alice/Library/Preferences/com.apple.universalaccess.plist'
        self.assertIn(ua_path, out)
        ua = plistlib.loads(out[ua_path])
        self.assertEqual(ua, {'reduceTransparency': True, 'reduceMotion': True})
        self.assertNotIn(seed.LOGIN, out)

        # Combined with accessibility_keyboard, both display options and keyboard keys are preserved.
        out_both = {
            path: data
            for path, data, *_ in seed.files(
                {
                    'user': 'alice',
                    'password': 'secret',
                    'reduce_transparency': True,
                    'accessibility_keyboard': True,
                },
                {},
            )
        }
        ua_both = plistlib.loads(out_both[ua_path])
        self.assertTrue(ua_both['reduceTransparency'])
        self.assertNotIn('reduceMotion', ua_both)
        self.assertTrue(ua_both['virtualKeyboardOnOff'])
        self.assertEqual(ua_both['AssistiveControlType'], 2)
        self.assertTrue(ua_both['virtualKeyboardEnabledByAccessibility'])
        login = plistlib.loads(out_both[seed.LOGIN])
        self.assertEqual(login['accessibilitySettings'], {'virtualKeyboardOnOff': True, 'AssistiveControlType': 2})

    def test_reserved_account_names_and_account_fault(self):
        # Service/system/Shared short names are rejected cleanly.
        self.assertEqual(seed.account_fault('_www', 'secret'), 'user')
        self.assertEqual(seed.account_fault('Shared', 'secret'), 'user')
        self.assertEqual(seed.account_fault('Alice', 'secret'), 'user')
        for reserved in ('root', 'daemon', 'nobody', 'shared', 'www', 'sshd', 'spotlight', 'windowserver', 'mysql'):
            self.assertEqual(seed.account_fault(reserved, 'secret'), 'reserved', reserved)
            with self.assertRaisesRegex(ValueError, 'account or folder of macOS'):
                list(seed.files({'user': reserved, 'password': 'secret'}, {}))

        self.assertEqual(seed.account_fault('alice', ''), 'password')
        self.assertEqual(seed.account_fault('alice', 'bad\0pw'), 'password')
        self.assertIsNone(seed.account_fault('alice', 'secret'))

        # Case-insensitive collision with an existing account in Data template originals.
        existing = plistlib.dumps({'name': ['Alice'], 'uid': ['502']}, fmt=plistlib.FMT_BINARY)
        with self.assertRaisesRegex(ValueError, 'already present'):
            list(seed.files({'user': 'alice', 'password': 'secret'}, {f'{seed.USERS}/Alice.plist': existing}))


if __name__ == '__main__':
    unittest.main()
