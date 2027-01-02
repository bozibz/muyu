#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for the offline AuxKC prototype and validator (tools/build-auxkc.py)."""
import importlib.util
from pathlib import Path
import plistlib
import struct
import tempfile
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('build_auxkc', ROOT / 'tools' / 'lab' / 'build-auxkc.py')
auxkc = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(auxkc)


def _write_fake_boot_kc(path, kc_uuid_bytes, span=0x5D40000):
    plist_bytes = plistlib.dumps({'_PrelinkKCID': kc_uuid_bytes, '_PrelinkInfoDictionary': []}, fmt=plistlib.FMT_XML)
    info_off = 0x4000
    seg_cmds = b''.join([
        auxkc._pack_segment('__TEXT', 0xFFFFFE0007004000, span, 0, 0x4000, 1, 1),
        auxkc._pack_segment(
            '__PRELINK_INFO', 0xFFFFFE0007004000 + span, 0x4000, info_off, 0x4000, 1, 1,
            sections=[{'sectname': '__info', 'addr': 0xFFFFFE0007004000 + span, 'size': len(plist_bytes), 'offset': info_off}],
        ),
    ])
    header = struct.pack('<8I', auxkc.MH_MAGIC_64, auxkc.CPU_TYPE_ARM64, 2, auxkc.MH_FILESET, 2, len(seg_cmds), 0, 0)
    buf = bytearray(info_off + 0x4000)
    buf[0:32] = header
    buf[32:32 + len(seg_cmds)] = seg_cmds
    buf[info_off:info_off + len(plist_bytes)] = plist_bytes
    path.write_bytes(buf)


class TestBuildAuxKC(unittest.TestCase):
    def test_check_module_muyu_backlight_is_clean(self):
        res = auxkc.check_module(ROOT / 'drivers/board/muyu/backlight/MuyuBacklight.json')
        self.assertTrue(res['standalone_clean'], res)
        self.assertEqual(res['bundle'], 'com.unixnu.driver.MuyuBacklight')
        self.assertEqual(res['native_libs'], [])
        self.assertEqual(res['cross_calls'], {})
        self.assertGreater(res['branch26_headroom_bytes'], 0)

    def test_check_module_flags_cross_kext_dependencies(self):
        res = auxkc.check_module(ROOT / 'drivers/soc/bluetooth/Sm8750Bluetooth.json')
        self.assertFalse(res['standalone_clean'])
        self.assertTrue(res['native_libs'])
        self.assertIn('NativeUfs', res['cross_calls'])

    def test_synth_and_validate_with_matching_boot_kc(self):
        boot_uuid = uuid.UUID('11111111-2222-3333-4444-555555555555')
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            aux_path = tmp_path / 'auxkc.bin'
            boot_path = tmp_path / 'bootkc.bin'
            _write_fake_boot_kc(boot_path, boot_uuid.bytes)
            auxkc.synthesize_auxkc(
                aux_path,
                ROOT / 'drivers/board/muyu/backlight/MuyuBacklight.json',
                str(boot_uuid),
            )
            res = auxkc.validate_auxkc(aux_path, boot_kc_path=boot_path)
            self.assertTrue(res['ok'], res)
            self.assertTrue(res['has_receipt'])
            self.assertEqual(res['entries'], ['com.unixnu.driver.MuyuBacklight'])
            self.assertEqual(res['fixups']['levels'], {0: 1, 3: 1})
            self.assertEqual(res['warnings'], [])

    def test_validate_rejects_boot_kc_uuid_mismatch(self):
        boot_uuid = uuid.UUID('11111111-2222-3333-4444-555555555555')
        other_uuid = uuid.UUID('aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee')
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            aux_path = tmp_path / 'auxkc.bin'
            boot_path = tmp_path / 'bootkc.bin'
            _write_fake_boot_kc(boot_path, other_uuid.bytes)
            auxkc.synthesize_auxkc(
                aux_path,
                ROOT / 'drivers/board/muyu/backlight/MuyuBacklight.json',
                str(boot_uuid),
            )
            res = auxkc.validate_auxkc(aux_path, boot_kc_path=boot_path)
            self.assertFalse(res['ok'])
            self.assertTrue(any('_BootKCID' in e for e in res['errors']), res['errors'])

    def test_validate_rejects_bad_cache_level_and_rw_after_ro(self):
        boot_uuid = uuid.UUID('11111111-2222-3333-4444-555555555555')
        with tempfile.TemporaryDirectory() as tmp:
            aux_path = Path(tmp) / 'bad.bin'
            auxkc.synthesize_auxkc(
                aux_path,
                ROOT / 'drivers/board/muyu/backlight/MuyuBacklight.json',
                str(boot_uuid),
                include_receipt=False,
                pointer_levels=(2,),
                rw_after_ro=True,
            )
            res = auxkc.validate_auxkc(aux_path)
            self.assertFalse(res['ok'])
            self.assertTrue(any('cacheLevel=2' in e for e in res['errors']), res['errors'])
            self.assertTrue(any('RW segment' in e for e in res['errors']), res['errors'])
            self.assertTrue(any('__aux_kc_receipt' in w for w in res['warnings']), res['warnings'])

    def test_validate_warns_on_branch26_overflow(self):
        boot_uuid = uuid.UUID('11111111-2222-3333-4444-555555555555')
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            aux_path = tmp_path / 'auxkc.bin'
            boot_path = tmp_path / 'bootkc.bin'
            _write_fake_boot_kc(boot_path, boot_uuid.bytes, span=0x08000000)
            auxkc.synthesize_auxkc(
                aux_path,
                ROOT / 'drivers/board/muyu/backlight/MuyuBacklight.json',
                str(boot_uuid),
            )
            res = auxkc.validate_auxkc(aux_path, boot_kc_path=boot_path)
            self.assertTrue(res['ok'], res)
            self.assertTrue(any('BRANCH26' in w for w in res['warnings']), res['warnings'])


if __name__ == '__main__':
    unittest.main()
