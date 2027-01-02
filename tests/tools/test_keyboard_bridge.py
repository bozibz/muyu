#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline source selection, counter compatibility and no-hardware dry runs."""
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
from unittest.mock import patch

repo = Path(__file__).resolve().parents[2]
bench = repo/'tools/lab/bench'
api = runpy.run_path(str(bench/'check-keyboard-bridge.py'))
build = runpy.run_path(str(repo/'tools/build'))


def snapshot(values):
    return ''.join(f'kb_{k}={v}\n' for k,v in values.items())


def reject(text):
    try:
        api['classify'](text)
    except ValueError:
        return
    raise AssertionError('unqualified ROM snapshot accepted')


legacy = dict(api['EXPECTED'],probe_err=1,read_err=1)
modern = dict(legacy,read_err=0,probe_read_err=1,probe_bad_frame=0,probe_i2c=4,
              rom_id=200,fw_source=0,keyboard_sent=0,consumer_sent=0)
old = api['classify'](snapshot(legacy))
assert old['recorded_read_errors']==1 and not old['runtime_errors_separated']
assert old['probe_read_errors'] is None
current = api['classify'](snapshot(modern))
assert current['runtime_errors_separated'] and current['probe_read_errors']==1
assert api['classify'](snapshot(dict(modern,fw_source=3)))['bridge_wait']
for key,val in [('rom_id',199),('fw_source',1),('fw_source',2),('read_err',1),('probe_err',2),
                ('probe_i2c',0),('epoch',1),('rails',-1),('att',1),('irq',1),('frames',1),('fw',4),
                ('keyboard_sent',1),('consumer_sent',1),('hid_err',1),('mt_sent',1)]:
    reject(snapshot(dict(modern,**{key:val})))
reject(snapshot(dict(legacy,read_err=2)))
reject(snapshot(dict(legacy,rom_id=200)))
reject(snapshot(modern)+'kb_epoch=0\n')

with tempfile.TemporaryDirectory() as folder:
    d = Path(folder)
    # A sealed PATH prevents the host's real sysctl from ever running.
    (d/'awk').symlink_to(shutil.which('awk'))
    fake = d/'sysctl'
    fake.write_text("""#!/bin/sh
case "$2" in
    kern.muyu_keyboard_diag) echo '""" + ' '.join(f'{k}={v}'for k,v in modern.items()) + """ secret=omitted' ;;
    machdep.muyu_touch_stats) echo 'frames=11 native_sent=9 native_err=0 pen_session=0 pen_events=0 other=omitted' ;;
    *) exit 4 ;;
esac
""")
    fake.chmod(0o700)
    output = subprocess.check_output(['/bin/sh',bench/'muyu-input-counters.sh'],text=True,env={'PATH':str(d)})
    assert 'omitted' not in output and 'touch_native_sent=9\n' in output
    assert api['classify'](output)==current
    bridge = d/'unrelated.bin'
    bridge.write_bytes(bytes(82716))
    for src in (bridge,d/'alias'):
        if src!=bridge: src.symlink_to(bridge)
        try:
            api['BRIDGE']['checked_image'](src)
        except ValueError:
            continue
        raise AssertionError('unmatched image accepted')
    cache = d/'native-kexts-16k/MuyuKeyboard/objects.json'
    cache.parent.mkdir(parents=True)
    for old_mode in (False,True):
        names = ['MuyuKeyboard.o'] + (['KeyboardBridge.o'] if old_mode else [])
        cache.write_text(json.dumps(names))
        for new_mode in (False,True):
            path = bridge if new_mode else None
            assert build['keyboard_selection_changed'](d,'mixed16k',path)==(old_mode!=new_mode)
    calls = []
    fn = build['in_container']
    with patch.dict(fn.__globals__,dict(run=lambda *args:calls.append(args),build_jobs=lambda:'1',
                                      compile_cache_args=lambda _:[])):
        fn(d,d,'fixture','drivers.py','--mvp-ro')
        fn(d,d,'fixture','drivers.py','--mvp-ro',keyboard_bridge=bridge)
    assert '--keyboard-bridge' not in calls[0] and '--keyboard-bridge' in calls[1]
    assert f'{bridge.resolve()}:/muyu-keyboard-bridge.bin:ro' in calls[1]
print('O81 bridge: legacy and separate counters, wrong state, private mount, cache reversal and anonymous sampling passed')
