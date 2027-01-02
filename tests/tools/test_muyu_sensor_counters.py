#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the sensor counter allowlist with only mock system commands on PATH."""
from pathlib import Path
import shutil
import subprocess
import tempfile

script = Path(__file__).resolve().parents[2]/'tools/lab/bench/muyu-sensor-counters.sh'
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    (d/'awk').symlink_to(shutil.which('awk'))
    (d/'sysctl').write_text("""#!/bin/sh
echo 'als: rx=3 smp=2 err=0 mlux=999999 nits=999999 man=999999'
echo 'rpc_note: omitted'
if [ "$CASE" = failure ]; then exit 3; fi
if [ "$CASE" = duplicate ]; then echo 'als: smp=3'; fi
""")
    (d/'ioreg').write_text("""#!/bin/sh
echo '   "CurrentLux" = 999999'
echo '   "muyu-sensors-orient" = 999999'
echo '   "erhai-swap-brightness-nits-16.16" = 999999'
case "$2" in
    MuyuSensors) echo '   "muyu-sensors-state" = "streaming"' ;;
    MuyuAlsHidService) echo '   "EventsDispatched" = 8' ;;
    ErhaiBacklight) echo '   "erhai-backlight-applied" = Yes' ;;
    PianoDpu) echo '   "muyu-display-phase" = "active"' ;;
    NativeGopDisplay)
        echo '   "erhai-swap-brightness-count" = 2'
        if [ "$CASE" = duplicate ]; then echo '   "erhai-swap-brightness-count" = 3';fi ;;
esac
if [ "$CASE" = failure ]; then exit 2; fi
""")
    for name in ('sysctl','ioreg'):
        (d/name).chmod(0o700)

    def counters(mode):
        result = subprocess.check_output(['/bin/sh',script],env={'PATH':str(d),'CASE':mode},text=True)
        return result.splitlines()

    expected = ['streaming=1','EventsDispatched=8','erhai-backlight-applied=1','display_active=1']
    assert counters('ok') == ['als_rx=3','als_smp=2','als_err=0',*expected,'erhai-swap-brightness-count=2']
    assert counters('failure') == []
    assert counters('duplicate') == expected
print('Sensor counter allowlist, failed reads, and duplicate service rejection passed')
