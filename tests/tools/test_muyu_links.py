#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the passive link collector against synthetic IOKit and interface records."""
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

bench = Path(__file__).resolve().parents[2]/'tools/lab/bench'
api = runpy.run_path(str(bench/'check-muyu-links.py'))
api['self_test']()
mock = r"""#!/bin/sh
set -eu
p=$(cat "$STATE")
case "${0##*/}" in
    date) echo $((1800000000+p)) ;;
    sysctl)
        case "$2" in
            kern.boottime) echo "kern.boottime: { sec = 1799999700, usec = 0 }" ;;
            kern.muyu_keyboard_diag)
                echo "muyu-kb: frames=$p probe_err=0 mt_sent=0 read_err=0 write_err=0 bad_frame=0 mouse_sent=0 hid_err=0 queries=5 ack_timeout=0 ack_reject=0 fw=0 note=do-not-emit"
                ;;
            machdep.muyu_touch_stats)
                echo "frames=$((100+p)) bad_hdr=0 spi_irqs=2 spi_fallbacks=0 wdog_reloads=0 pen_frames=0 pen_rel=0 pen_cap=0 raw=do-not-emit"
                ;;
            kern.muyu_dp_port)
                echo "state=hpd-high epoch=1 notices=1 cc=1 mux=2 svid=ff01 pin=3 lanes=4 hpd=1 last_irq=0 data=do-not-emit"
                ;;
            *) exit 3 ;;
        esac
        ;;
    ifconfig)
        test "$1" = en7
        echo 'inet 192.0.2.24 netmask fake'
        echo 'ether fixture-hardware-address'
        echo 'status: active'
        ;;
    netstat)
        test "$1 $2" = '-I en7'
        echo 'Name Mtu Network Address Ipkts Ierrs Ibytes Opkts Oerrs Obytes Coll'
        echo "en7 1500 <Link#7> fixture-hardware-address 1 0 $((100+p)) 2 0 $((45+p)) 0"
        ;;
    ioreg)
        echo '  "PrivateLabel" = "do-not-emit"'
        case "$2" in
            PianoWifi80211)
                echo '  "IOLinkStatus" = 3'
                # The BSD name belongs to the interface child.
                if [ "$1" = '-lrc' ]; then echo '  | |   "BSD Name" = "en7"';fi
                ;;
            Sm8750Bluetooth)
                echo '  "sm8750-bt-h4-sco-dropped" = 0'
                echo '  "sm8750-bt-voice-media" = "session=1 opened=1 routes=2 last=msbc unknown=do-not-emit tx='"$p"' txBytes='"$p"' rx='"$p"' rxBytes='"$p"' cleanRxBytes='"$p"' suspect=0 missing=0 partial=0 empty=0 oddPcm=0 invalidHeader=0 inconsistent=0 live=1 epoch=1 dropped=0 failed=0"'
                ;;
            IOBluetoothHCIController) echo '  "BluetoothTransportConnected" = Yes' ;;
            MuyuKeyboard) echo '  "muyu-keyboard-state" = "absent-parked"' ;;
            MuyuTouchHID) echo '  "MuyuPenWireEnabled" = No' ;;
        esac
        ;;
    *) exit 8 ;;
esac
"""
with tempfile.TemporaryDirectory() as tmp:
    d=Path(tmp)
    state=d/'state'
    for name in ['awk','cat','sed','sort']:
        (d/name).symlink_to(shutil.which(name))
    for name in ['ifconfig','ioreg','netstat','date','sysctl']:
        p=d/name
        p.write_text(mock)
        p.chmod(0o700)
    results=[]
    for n in (0,15):
        state.write_text(str(n))
        data=subprocess.check_output(['/bin/sh',bench/'muyu-links.sh'],text=True,
                                     env=dict(os.environ,PATH=str(d),STATE=str(state)))
        assert all(secret not in data for secret in ['do-not-emit','192.0.2','fixture-hardware-address'])
        results.append(api['parse'](data))
    verified=api['check'](*results)
    assert verified['wifi']['unverified_counts']['rx_bytes']==15 and not verified['wifi']['duplex_bytes']
    assert verified['bluetooth']['duplex_packets'] and not verified['bluetooth']['audio_quality_tested']
    assert verified['cover']['state']=='absent-parked' and not verified['pen']['input']
    assert not verified['wifi']['end_to_end_tested']
    assert verified['pen']['counts']['touch_frames']==15 and not verified['pen']['stroke_tested']
    assert verified['cover']['counts']['kb_frames']==15 and not verified['cover']['runtime_frames_observed']
    assert verified['dp']['matching_hpd'] and not verified['dp']['output_tested']
    a,b=results
    assert a['voice_live']==1 and a['voice_epoch']==1 and not a['voice_dropped'] and not a['voice_failed']

    def voice(x,y,status):
        actual = api['check'](x,y)['bluetooth']
        assert actual['status']==status and actual['duplex_packets']==(status=='traffic-observed'), actual
        assert not actual['audio_quality_tested']

    # Aggregate counters cannot distinguish a TX-only and an RX-only peer.
    # After overlap, two fresh snapshots of the sole remaining link can.
    x = dict(a,voice_opened=2,voice_live=2,voice_epoch=2)
    y = dict(b,voice_opened=2,voice_live=2,voice_epoch=2)
    voice(x,y,'ambiguous-links')
    u,v = [dict(t,voice_live=1,voice_epoch=3) for t in (x,y)]
    voice(u,v,'traffic-observed')
    voice(a,v,'different-link')
    voice(u,dict(v,voice_epoch=4),'different-link')
    voice(u,dict(v,voice_dropped=1),'transport-errors')
    voice(u,dict(v,voice_failed=1),'transport-errors')
    voice(dict(u,voice_dropped=1),v,'missing-or-reset')
    for field in api['VOICE_EPOCH']:
        voice(u,{k:value for k,value in v.items() if k!='voice_'+field},'missing-or-reset')
    legacy=[{k:value for k,value in t.items() if k not in ['voice_'+f for f in api['VOICE_EPOCH']]} for t in (x,y)]
    voice(*legacy,'ambiguous-links')
    voice(u,legacy[1],'missing-or-reset')
    voice(a,dict(b,voice_txBytes=255*b['voice_tx']+1),'inconsistent-length')
    voice(a,dict(b,voice_rxBytes=1,voice_cleanRxBytes=1),'inconsistent-length')
    voice(dict(a,voice_cleanRxBytes=2),b,'missing-or-reset')
    for bad in (dict(dp_state='stale'),dict(dp_cc=2),dict(dp_epoch=0),dict(dp_notices=0),
                dict(dp_hpd=0),dict(dp_svid='0000'),dict(dp_mux=3),dict(dp_pin=4),dict(dp_lanes=2)):
        assert not api['check'](a,dict(b,**bad))['dp']['matching_hpd']
    u=dict(a,cover_attached=1,cover_state='active')
    v=dict(b,cover_attached=1,cover_state='active')
    assert api['check'](u,v)['cover']['runtime_frames_observed']
    assert not api['check'](u,dict(v,cover_state='over-current'))['cover']['runtime_frames_observed']
    assert not api['check'](u,dict(v,kb_hid_err=1))['cover']['runtime_frames_observed']
    assert not api['check'](u,dict(v,kb_frames=0))['cover']['runtime_frames_observed']
print('Wi-Fi and HFP transport: anonymous fixture and independent interface selection passed')
