#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end tests of the unplugged screen-on experiment with a fake clock and IORegistry."""
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

BENCH = Path(__file__).resolve().parents[2] / 'tools/lab/bench'
check = runpy.run_path(str(BENCH / 'check-screen-idle.py'))['check']

# The test PATH has no native sysctl or ioreg. The only long-lived child
# stands in for the assertion, and the script's EXIT trap terminates it.
MOCK = r"""#!/bin/sh
set -eu
cmd=${0##*/}
t=$(cat "$STATE/time")
m=$(cat "$STATE/mode")
case "$cmd" in
  id) echo 0 ;;
  date) echo "epoch=$((1800000000 + t))" ;;
  sleep) echo $((t + $1)) > "$STATE/time" ;;
  caffeinate) exec /bin/sleep 60 ;;
  pgrep) echo 137 ;;
  sysctl)
    case "$1" in
      -w)
        new=${2##*=}
        echo "machdep.piano_dpu_idle_refresh: $m -> $new"
        echo "$new" > "$STATE/mode"
        ;;
      -n)
        case "$2" in
          machdep.piano_dpu_idle_refresh) echo "$m" ;;
          machdep.piano_dpu_idle_stats)
            echo "ms=$((t*1000)) low_ms=$((m*t*1000)) generation=$((m+1)) mode=$m enabled=$m pinned=0 hz=$((120-60*m)) drops=$m wakes=0 failures=0 underruns=0"
            ;;
          *) exit 2 ;;
        esac
        ;;
      kern.boottime)
        echo 'kern.boottime: { sec = 1800000000, usec = 0 }'
        echo 'machdep.piano_sleep: on; suspends 10 (aborted 0), last 10000 ms by timer'
        ;;
      *) exit 2 ;;
    esac
    ;;
  ioreg)
    case "$2" in
      AppleSmartBattery)
        epoch=$((1800000000 + t))
        # 10 mAh/min in A, 8 mAh/min in B. Start/end of B at t=210 and 630.
        b=$((t-210)); [ "$b" -ge 0 ] || b=0; [ "$b" -le 420 ] || b=420
        q=$((8000 - (10*t - 2*b)/60))
        port=1
        if [ -e "$STATE/plug" ] && [ "$t" -ge 420 ]; then port=3; fi
        echo '      "AppleRawExternalConnected" = No'
        echo '      "ExternalConnected" = No'
        echo '      "IsCharging" = No'
        echo '      "TelemetryValid" = Yes'
        echo '      "Voltage" = 4000'
        echo "      \"UpdateTime\" = $epoch"
        echo "      \"AppleRawCurrentCapacity\" = $q"
        echo "      \"MuyuStandbyGauge\" = {\"NowMs\"=$((epoch*1000)),\"NowPort\"=$port,\"NowUah\"=$((q*1000)),\"NowUv\"=4000000,\"NowBattery\"=1,\"NowCycle\"=$t,\"Sequence\"=10}"
        ;;
      NativeGopDisplay)
        echo '   | "piano-display-power" = Yes'
        echo '   | "frames-shown" = 702'
        ;;
      ErhaiBacklight)
        echo '    "IODisplayParameters" = {"brightness"={"min"=17,"max"=2047,"value"=1139}}'
        ;;
      PianoDpu)
        echo '      "piano-display-scanout" = Yes'
        echo '      "muyu-display-phase" = "active"'
        echo '      "muyu-display-restored" = 10'
        echo '      "piano-dpu-panel" = "awake"'
        echo '      "piano-dpu-late-wakes" = 0'
        echo '      "piano-dpu-frame-stalls" = 0'
        echo '      "piano-dpu-idle-bw-failures" = 0'
        echo "      \"piano-dpu-refresh-hz\" = $((120-60*m))"
        reduced=No; if [ "$m" -eq 1 ]; then reduced=Yes; fi
        echo "      \"piano-dpu-idle-bw-reduced\" = $reduced"
        ;;
      *) exit 2 ;;
    esac
    ;;
  *) exit 2 ;;
esac
"""


def run(folder, plug=False):
    target = folder/('plug' if plug else 'normal')
    (folder/'time').write_text('0\n')
    (folder/'mode').write_text('1\n')
    if plug:
        (folder/'plug').touch()
        target = folder/'interrupted'
    proc = subprocess.run(['/bin/sh', BENCH/'screen-idle.sh', target, '180'],
                          env={'PATH': str(folder), 'STATE': str(folder)}, capture_output=True, text=True, timeout=30)
    assert (folder/'mode').read_text().strip() == '1'
    if plug:
        assert proc.returncode and 'USB' in proc.stderr and not (target/'complete').exists(), proc.stderr
    else:
        assert proc.returncode == 0, proc.stderr
    return target


def test_screen_idle():
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        for name in ('mkdir', 'awk', 'grep', 'cat'):
            (folder/name).symlink_to(shutil.which(name))
        for name in ('id', 'date', 'sleep', 'caffeinate', 'pgrep', 'sysctl', 'ioreg'):
            (folder/name).write_text(MOCK)
            (folder/name).chmod(0o700)
        evidence = run(folder)
        result = check(evidence)
        assert abs(result['control_w'] - 2.4) < .001
        assert abs(result['idle_w'] - 1.92) < .001
        assert abs(result['saving_percent'] - 20) < 1e-6
        assert result['direction'] == 'lower in both pairs'
        assert result['brightness'] == 1139
        data = evidence/'2-60.txt'
        original = data.read_text()
        for before, after in (
            ('"NowPort"=1', '"NowPort"=3'), ('"NowPort"=1', '"NowPort"=0'),
            ('"NowBattery"=1', '"NowBattery"=0'), ('"IsCharging" = No', '"IsCharging" = Yes'),
            ('"NowMs"=', '"NowMs"=99,'), ('"NowUv"=4000000', '"NowUv"=4050000'),
            ('"Sequence"=10', '"Sequence"=11'), ('"value"=1139', '"value"=1070'),
            ('suspends 10', 'suspends 11'), ('windowserver=137', 'windowserver=138'),
            ('"piano-display-power" = Yes', '"piano-display-power" = No'),
            ('"piano-dpu-frame-stalls" = 0', '"piano-dpu-frame-stalls" = 1'),
            ('"frames-shown" = 702', '"frames-shown" = 1200'),
            ('generation=2', 'generation=3'), ('enabled=1', 'enabled=0'),
            ('low_ms=300000', 'low_ms=120000'), ('underruns=0', 'underruns=1'),
            ('"piano-dpu-refresh-hz" = 60', '"piano-dpu-refresh-hz" = 120'),
        ):
            assert before in original, before
            data.write_text(original.replace(before, after))
            try:
                check(evidence)
            except ValueError:
                pass
            else:
                raise AssertionError(f'accepted {before} -> {after}')
        data.write_text(original)
        check(evidence)
        run(folder, True)
    print('Screen-on ABBA: synthetic energy conversion, 18 invalidations, reverse USB and restoration passed')


if __name__ == '__main__':
    test_screen_idle()
