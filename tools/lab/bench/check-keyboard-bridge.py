#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline only. Match an anonymous ROM-wait snapshot to the pinned O81 board bridge."""
import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[3]
KB = ROOT/'drivers/board/muyu/keyboard'
BRIDGE = runpy.run_path(str(ROOT/'tools/build-support/keyboard_bridge.py'))
EXPECTED = dict(st=8, fw=2, rails=1, irq=0, att=0, frames=0, queries=0, epoch=0,
                bad_frame=0, write_err=0, hid_err=0, mouse_sent=0, mt_sent=0)
EXTRA = {'rom_id','probe_err','read_err','probe_read_err','probe_bad_frame','probe_i2c',
         'fw_source','keyboard_sent','consumer_sent'}


def classify(text):
    fields = {}
    for line in text.splitlines():
        name, sep, value = line.partition('=')
        if not name.startswith('kb_') or name[3:] not in (EXPECTED.keys() | EXTRA):
            continue
        key = name[3:]
        if not sep or key in fields or not re.fullmatch(r'[0-9]{1,10}',value) or int(value) >= 2**32:
            raise ValueError('duplicate or invalid keyboard counter')
        fields[key] = int(value)
    if any(fields.get(k) != v for k,v in EXPECTED.items()) or not {'probe_err','read_err'} <= fields.keys():
        raise ValueError('not an isolated first ROM wait')
    if fields['probe_err'] >= 3 or any(fields.get(k,0) for k in ('keyboard_sent','consumer_sent')):
        raise ValueError('unexpected runtime activity or exhausted probe budget')
    modern = EXTRA - {'probe_err','read_err'}
    if modern & fields.keys():
        if not modern <= fields.keys():
            raise ValueError('partial separated probe counters')
        if (fields['rom_id'] != 0xc8 or fields['fw_source'] not in (0,3) or fields['read_err'] or
                fields['probe_read_err'] + fields['probe_bad_frame'] != fields['probe_err'] or
                fields['probe_i2c'] > 6 or bool(fields['probe_i2c']) != bool(fields['probe_read_err'])):
            raise ValueError('inconsistent ROM or probe evidence')
        source = 'reported'
        read = fields['probe_read_err']
    else:
        # Do not recast old mixed read errors as measured runtime zeros.
        if fields['read_err'] != fields['probe_err']:
            raise ValueError('unexplained legacy read failure')
        source = 'inferred-from-fw-2'
        read = None
    return dict(rom_id=0xc8, rom_id_source=source, probe_attempt_misses=fields['probe_err'],
                probe_read_errors=read, recorded_read_errors=fields['read_err'],
                runtime_errors_separated=read is not None, bridge_wait=True)


def verify(snapshot, image):
    summary = classify(snapshot)
    data = BRIDGE['checked_image'](image)
    info = runpy.run_path(str(KB/'tests/check_keyboard_firmware.py'))['inspect']('mcu',data)
    # Compile the same parser, source selection and retry logic as the driver.
    # The host fixture never connects to any hardware or calls the loader.
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp)/'keyboard_stock_host'
        subprocess.run(['clang++','-std=c++20','-Wall','-Wextra','-Werror','-I',KB,
                        '-I',ROOT/'drivers/common/include',KB/'tests/keyboard_stock_host.cpp','-o',exe],check=True)
        subprocess.run([exe,image],stdout=subprocess.DEVNULL,check=True)
    if BRIDGE['checked_image'](image) != data:
        raise ValueError('bridge input changed during native check')
    return dict(**summary, bridge_app=info['app'], code_bytes=info['code_bytes'],
                input_sha256=BRIDGE['SHA256'], host_parser_matched=True, hardware_written=False,
                runtime_verified=False, cover_presence_verified=False, hid_verified=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--board',type=Path,required=True,help='previously saved anonymous kb_* counters')
    parser.add_argument('--mcu',type=Path,required=True,help='local O81 MCU_Upgrade.bin')
    args=parser.parse_args()
    try:
        print(json.dumps(verify(args.board.read_text(),args.mcu),indent=2))
    except (OSError,ValueError,subprocess.CalledProcessError) as err:
        parser.error(str(err) if isinstance(err,ValueError) else 'local input or native check failed')
