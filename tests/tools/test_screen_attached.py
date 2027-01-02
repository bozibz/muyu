#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the real wired sampler with synthetic IOKit filters, without waiting or using a device."""
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import unittest

BENCH=Path(__file__).resolve().parents[2]/'tools/lab/bench'
api=runpy.run_path(str(BENCH/'check-screen-attached.py'))

MOCK=r"""#!/bin/sh
set -eu
t=$(cat "$CLOCK")
epoch=$((1800000000+t))
case "${0##*/}" in
  date) echo "${2%=%s}=$epoch"|cut -c2- ;;
  ifconfig) test "$1" = en7; echo 'status: active' ;;
  caffeinate|uptime) : ;;
  pgrep) echo 100 ;;
  sleep) echo $((t+$1)) > "$CLOCK" ;;
  sysctl) case "$1" in
      kern.boottime) echo "kern.boottime: { sec = 1799999500, usec = 0 }" ;;
      -n) echo "ms=$((t*1000)) low_ms=0 generation=1 mode=0 enabled=0 pinned=0 hz=120 drops=0 wakes=0 failures=0 underruns=0" ;;
      *) : ;;
  esac ;;
  ioreg) case "$2" in
    PianoUsbNet)
      if [ "${MOCK_NCM:-}" = absent ];then exit 0;fi
      echo '    |   "BSD Name" = "en7"'
      if [ "${MOCK_NCM:-}" = mixed ];then echo '  "BSD Name" = "en1"';fi
      ;;
    MuyuSensors) echo '    "muyu-sensors-state" = "streaming"' ;;
    AppleSmartBattery)
      # A boundary crossing during ioreg is valid if the publication falls
      # within the measured read interval. Simulate a fractional reading.
      echo '  "PrivateData" = "do-not-emit"'
      echo '  "TelemetryValid" = Yes'
      echo '  "ExternalConnected" = Yes'
      echo '  "AppleRawExternalConnected" = Yes'
      echo '  "IsCharging" = Yes'
      echo '  "Voltage" = 4211'
      echo '  "Temperature" = 3400'
      echo '  "AppleRawCurrentCapacity" = 6771'
      echo '  "PowerTelemetryData" = {"SystemPowerIn"=5500,"BatteryPower"=2400,"SystemLoad"=3100}'
      echo "  \"UpdateTime\" = $epoch"
      echo "  \"MuyuStandbyGauge\" = {\"NowMs\"=$((epoch*1000+930)),\"NowPort\"=2,\"NowBattery\"=0,\"NowCycle\"=$t,\"Sequence\"=0,\"NowUah\"=6771000,\"NowUv\"=4211100}"
      ;;
    MuyuThermal)
      echo '  "ThermalStage" = 0'
      echo '  "Mm0VoteResult" = 0'
      echo '  "BusVoteConfirmed" = Yes'
      echo '  "BusVoteFailures" = 0'
      echo '  "muyu-bus-burst" = No'
      echo '  "BusDdrMHz" = 1555'
      ;;
    NativeGopDisplay)
      echo '  "frames-shown" = 7'
      echo '  "piano-display-power" = Yes'
      ;;
    ErhaiBacklight)
      echo '  "IODisplayParameters" = {"brightness"={"value"=1132},"BrightnessMilliNits"={"value"=53655}}'
      ;;
    PianoDpu)
      echo '  "piano-dpu-refresh-hz" = 120'
      echo '  "piano-dpu-panel" = "awake"'
      echo '  "muyu-display-phase" = "active"'
      echo '  "piano-display-scanout" = Yes'
      echo '  "piano-dpu-frame-stalls" = 0'
      echo '  "piano-dpu-late-wakes" = 0'
      echo '  "muyu-display-restored" = 0'
      ;;
    *) exit 10 ;;
  esac ;;
  *) exit 11 ;;
esac
"""


class WiredTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp=tempfile.TemporaryDirectory()
        root=Path(cls.tmp.name).resolve()
        for exe in ['mkdir','awk','cat','cut']:
            (root/exe).symlink_to(shutil.which(exe))
        for name in ['ioreg','sysctl','date','sleep','pgrep','ifconfig','uptime','caffeinate']:
            f=root/name
            f.write_text(MOCK)
            f.chmod(0o700)
        (root/'clock').write_text('0')
        cls.table=root/'test trial'
        subprocess.run(['/bin/sh',BENCH/'screen-attached.sh',cls.table],check=True,
                       env={'PATH':str(root),'CLOCK':str(root/'clock')})
        cls.fixture=(cls.table/'0.txt').read_text()
        cls.samples=[api['parse']((cls.table/(str(t)+'.txt')).read_text())for t in range(0,601,10)]

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_real_filter_and_trace(self):
        self.assertNotIn('do-not-emit',self.fixture)
        x=api['check'](self.table)
        self.assertAlmostEqual(x['load_w'],3.1)
        self.assertEqual(x['usb_interface'],'en7')
        self.assertTrue(x['sensor_stream_checked'])
        self.assertEqual(x['min_age_ms'],-930)
        self.assertEqual(x['ddr_requests'],{1555:61})
        self.assertEqual(x['seconds'],600)

    def test_rounded_dates_do_not_accept_old_values(self):
        # Same 1.112 s negative offset as a rejected setup run. Only the
        # true after-timestamp allows a publication crossing the second.
        sample=self.fixture.replace('1800000060930','1800000061112')
        with self.assertRaisesRegex(ValueError,'stale'):
            api['parse'](sample)
        self.assertEqual(api['parse'](sample.replace('epoch=1800000060','epoch=1800000061'))['age_ms'],-112)
        for bad in ['epoch=1800000059','epoch=1800000063']:
            with self.assertRaisesRegex(ValueError,'unbounded'):
                api['parse'](sample.replace('epoch=1800000060',bad))

    def test_ncm_and_sensor_scope(self):
        root=self.table.parent
        for mode in ('absent','mixed'):
            p=subprocess.run(['/bin/sh',BENCH/'screen-attached.sh',root/mode],
                            env={'PATH':str(root),'CLOCK':str(root/'clock'),'MOCK_NCM':mode})
            self.assertNotEqual(p.returncode,0)
            self.assertFalse((root/mode/'0.txt').exists())
        for old,new in [('usb_if=en7','usb_if=wifi'),('sensors=streaming','sensors=active-awaiting-qrtr'),
                        ('usb_if=en7',''),('sensors=streaming','')]:
            with self.assertRaises(ValueError):
                api['parse'](self.fixture.replace(old,new))
        previous=self.fixture.replace('sensors=streaming','').replace('usb_if=en7','')
        self.assertIsNone(api['parse'](previous)['interface'])
        for changed in ('en1',None):
            with self.assertRaises(ValueError):
                api['summarize']([dict(self.samples[0],interface=changed),*self.samples[1:]])

    def test_rejections(self):
        for k,from_,to in [('port','"NowPort"=2','"NowPort"=3'),('display','"awake"','"off"'),
                           ('direction','"IsCharging" = Yes','"IsCharging" = Unknown'),
                           ('stale','1800000060930','1800000051999'),('units','6771000','6671000'),
                           ('state','"ThermalStage" = 0','"ThermalStage" = 1'),
                           ('reading','"SystemLoad"=3100','"SystemLoad"=3000')]:
            with self.subTest(key=k), self.assertRaises(ValueError):
                api['parse'](self.fixture.replace(from_,to))
        for key,v in [('charge',False),('windowserver',999),('cycle',0),('frames',100),('burst',True),
                      ('light',200),('sequence',1),('boot',1),('underruns',1)]:
            bad=list(self.samples)
            bad[32]=dict(bad[32],**{key:v})
            with self.subTest(key=key), self.assertRaises(ValueError):
                api['summarize'](bad)
        with self.assertRaises(ValueError):
            api['summarize'](self.samples[:-1])

    def test_burst_modes(self):
        enabled=self.fixture.replace('"muyu-bus-burst" = No','"muyu-bus-burst" = Yes')
        self.assertEqual(api['parse'](enabled)['burst_mode'],1)
        def mark(text, mode):
            return text+'\n  "muyu-bus-burst-mode" = '+str(mode)+'\n'
        self.assertEqual(api['parse'](mark(enabled,2))['burst_mode'],2)
        for bad in (mark(enabled,3),mark(enabled,0),mark(self.fixture,2),mark(mark(enabled,2),2)):
            with self.assertRaises(ValueError):
                api['parse'](bad)
        a=[dict(t,burst=True,burst_mode=1) for t in self.samples]
        b=[dict(t,burst=True,burst_mode=2) for t in self.samples]
        self.assertEqual(api['compare'](api['summarize'](a),api['summarize'](b))['change_w'],0.)
        with self.assertRaises(ValueError):
            api['summarize'](a[:30]+b[30:])

    def test_signed_and_compare(self):
        self.assertEqual(api['signed']((1<<64)-350),-350)
        x=api['summarize'](self.samples)
        mode=[dict(s,mode=1,low=s['elapsed'],rate=60,load_mw=2600,battery_mw=2900)for s in self.samples]
        y=api['summarize'](mode)
        self.assertAlmostEqual(api['compare'](x,y)['change_w'],-.5)
        self.assertEqual(api['compare'](x,y)['blocks_lower'],10)
        self.assertEqual(api['compare'](x,dict(x,burst=True,burst_mode=1))['change_w'],0.)
        with self.assertRaises(ValueError):
            api['compare'](x,dict(y,burst=True,burst_mode=1))
        for key,v in [('charging',False),('temp_c',36.1),('nits',40),('brightness',2300)]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                api['compare'](x,dict(y,**{key:v}))


if __name__=='__main__':
    unittest.main()
