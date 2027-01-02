#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline station collector tests. No system network tools on the mock PATH."""
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

bench = Path(__file__).resolve().parents[2]/'tools/lab/bench'
checker = bench/'check-muyu-links.py'
api = runpy.run_path(str(checker))
mock = r'''#!/bin/sh
set -eu
case "${0##*/}" in
    date) echo $((1800000000+P)) ;;
    sysctl)
        case "$2" in
            kern.boottime) echo '{ sec = 1799999700, usec = 123456 }' ;;
            machdep.piano_wifi_datapath)
                n=$((90+2*P))
                echo "depth=0 queued=$n posted=$n tx_drops=0 queued_data=$((70+2*P)) pending_data=0"
                echo "rx_submitted=$((50+3*P)) rx_drops=0 enobufs=0 family_drops=0 send_down=0 send_size=0 hidden=private"
                case "$CASE" in
                    bad-driver) echo 'rx_submitted=0' ;;
                    partial-driver) exit 2 ;;
                esac ;;
            *) exit 6 ;;
        esac ;;
    ioreg)
        echo '  "Ignored" = "private"'
        case "$2" in
            PianoWifi80211)
                if [ "$CASE" = absent ];then exit 0;fi
                epoch=9
                if [ "$CASE" = switching ] && [ -e "$STATE" ];then epoch=10;fi
                echo "  \"muyu-wifi-transfer\" = \"v=1 controller=4294967297 interface=4294967300 epoch=$epoch\""
                echo '  "IOLinkStatus" = 3'
                echo "  |    \"BSD Name\" = \"$STA\""
                if [ "$CASE" = stale-name ];then echo "  | \"IOInterfaceName\" = \"$NCM\"";fi
                if [ "$CASE" = duplicate ];then echo "  |   \"BSD Name\" = \"$STA\"";fi
                echo 1 > "$STATE" ;;
            PianoUsbNet)
                echo "  |   \"BSD Name\" = \"$NCM\""
                if [ "$CASE" = alias ];then echo "  | \"IOInterfaceName\" = \"$STA\"";fi
                if [ "$CASE" = unknown-usb ];then exit 3;fi ;;
            *) exit 6 ;;
        esac ;;
    ifconfig)
        test "$1" = "$STA"
        echo 'private'
        case "$CASE" in
            inactive) echo 'status: inactive' ;;
            *) echo 'status: active' ;;
        esac
        # Synthetic fragments stay in the pipe. Only family flags leave awk.
        case "$CASE" in
            local) printf 'inet %d.%d.%d.%d\n' 169 254 9 7 ;;
            v6) printf 'inet6 %s::%d\n' fdcc 1 ;;
            pending) printf 'inet6 %s::%d tentative\n' fdcc 1 ;;
            *) printf 'inet %d.%d.%d.%d\n' 192 0 2 7 ;;
        esac ;;
    netstat)
        test "$1 $2 $3 $4" = "-I $STA -b -n"
        echo 'Name Mtu Network Address Ierrs Ipkts Ibytes Obytes Oerrs Opkts Coll'
        echo "$NCM 1500 <Link#3> private 0 99999 9999999 9999999 0 99999 0"
        echo "$STA 1500 other private 0 88888 8888888 8888888 0 88888 0"
        rx=$((5000+300*P))
        if [ "$CASE" = huge ];then rx=9223372036854775812;fi
        if [ "$CASE" = malformed ];then rx=bad;fi
        row="$STA 1500 <Link#8> private 0 $((50+3*P)) $rx $((7000+200*P)) 0 $((70+2*P)) 0"
        echo "$row"
        if [ "$CASE" = duplicate-stats ];then echo "$row";fi
        if [ "$CASE" = partial-stats ];then exit 1;fi ;;
    *) exit 7 ;;
esac
'''


def collect(p, case='normal', sta='en1', ncm='en2'):
    state = d/'seen'
    state.unlink(missing_ok=True)
    env = dict(PATH=str(d), P=str(p), CASE=case, STA=sta, NCM=ncm, STATE=str(state))
    raw = subprocess.check_output(['/bin/sh', bench/'muyu-links.sh', '--wifi-only'], env=env, text=True)
    assert 'private' not in raw and '.' not in raw and ':' not in raw
    report = api['parse'](raw)
    assert set(report) <= {'boot','seconds','wifi','flags','active','ipv4','ipv6',*api['WIFI_PACKETS'],
                           *(k for k in api['FIELDS'] if k.startswith('wifi_'))}
    return report


def checked(a, b, status, passed=False):
    r = api['check'](a,b)['wifi']
    assert r['status'] == status, (r['status'],status)
    assert r['duplex_bytes'] is passed
    assert not any(r[k] for k in ('application_tested','end_to_end_tested','radio_ack_tested'))
    return r


def driver(snapshot, **values):
    return dict(snapshot, **{prefix+k: v for prefix in api['WIFI_PREFIXES'] for k,v in values.items()})


with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    for tool in ('awk','sed','cat','sort'):
        (d/tool).symlink_to(shutil.which(tool))
    for tool in ('sysctl','date','ioreg','ifconfig','netstat'):
        (d/tool).write_text(mock)
        (d/tool).chmod(0o700)
    a,b = collect(0),collect(9)
    report = checked(a,b,'traffic-observed',True)
    assert report['driver']['inner']['new_data_posted_min'] == 18
    assert report['counts'] == dict(rx_bytes=2700,tx_bytes=1800,rx_packets=27,tx_packets=18,rx_errors=0,tx_errors=0)
    assert report['ip_configured'] and report['link_active'] and report['same_window']
    c,e = (collect(t,sta='en2',ncm='en1') for t in (0,9))
    assert checked(c,e,'traffic-observed',True)['counts'] == report['counts']
    checked(a,e,'different-interface')
    checked(a,collect(9,ncm='en1'),'ambiguous')
    assert collect(9,'huge')['rx_bytes'] == 9223372036854775812
    for case,status in [('switching','unstable'),('duplicate','ambiguous'),('absent','unavailable'),
                        ('stale-name','ambiguous'),('alias','ambiguous'),
                        ('unknown-usb','unavailable'),('bad-driver','missing-driver-counters'),
                        ('partial-driver','missing-driver-counters'),('partial-stats','incomplete-window'),
                        ('malformed','incomplete-window'),('duplicate-stats','incomplete-window'),
                        ('inactive','link-inactive'),('local','no-ip'),('pending','no-ip')]:
        checked(a,collect(9,case),status)
    v6 = collect(9,'v6')
    checked(a,v6,'ip-family-changed')
    checked(collect(0,'v6'),v6,'traffic-observed',True)
    for values,status in [
        (dict(wifi_controller=4),'different-controller'),(dict(wifi_interface=4),'different-interface'),
        (dict(wifi_index=4),'different-interface'),(dict(wifi_boot_usec=0),'different-boot'),
        (dict(wifi_epoch=10),'queue-restarted'),(dict(wifi_epoch=0),'incomplete-window'),
        (dict(wifi_until=b['seconds']+4),'stale-or-overlapping'),(dict(wifi_v=2),'incomplete-window'),
        (dict(rx_errors=1),'transport-errors'),(dict(tx_errors=1),'transport-errors'),
        (dict(rx_packets=49),'missing-or-reset'),(dict(tx_bytes=1),'missing-or-reset'),
        (dict(rx_packets=50),'inconsistent-frame-count'),(dict(rx_bytes=5001),'inconsistent-frame-count'),
        (dict(rx_bytes=5000,rx_packets=50),'no-duplex-traffic'),(dict(rx_packets=76),'unmatched-counters'),
        (dict(wifi_after_rx_submitted=76),'driver-counter-reset'),(dict(wifi_depth=1),'inconsistent-queue'),
        (dict(wifi_queued_data=1000),'inconsistent-queue'),(dict(wifi_rx_submitted=2**32),'missing-driver-counters'),
    ]:
        checked(a,dict(b,**values),status)
    for k in api['WIFI_LOSS']:
        values = {k:1}
        if k=='tx_drops':
            values.update(queued=109)
        checked(a,driver(b,**values),'transport-errors')
    for prefix in api['WIFI_PREFIXES']:
        for key in api['WIFI_DRIVER']:
            partial = b.copy()
            del partial[prefix+key]
            checked(a,partial,'missing-driver-counters')
    # Valid bracket skew. The middle of the interval captures only 26 of 27 RX frames.
    skew = checked(a,dict(b,wifi_rx_submitted=76),'traffic-observed',True)
    assert skew['byte_floor'] == dict(rx=1100,tx=1800)
    one_pending = driver(b,depth=1,pending_data=1,posted=107)
    assert checked(a,one_pending,'traffic-observed',True)['byte_floor'] == dict(rx=2700,tx=238)
    checked(a,driver(b,rx_submitted=50),'no-driver-progress')
    # Data admitted in this window is all pending, despite positive total posts.
    backlog = driver(a,depth=18,pending_data=18,posted=72)
    pending = driver(b,depth=18,pending_data=18,posted=90)
    checked(backlog,pending,'no-driver-progress')
    for values in [dict(boot=2),dict(seconds=a['seconds']),dict(seconds=a['seconds']+3601)]:
        try:
            api['check'](a,dict(b,**values))
        except ValueError:
            continue
        raise AssertionError('invalid sample interval')
    for label,snapshot in [('a',a),('b',b)]:
        (d/label).write_text(''.join(f'{k}={v}\n' for k,v in snapshot.items()))
    cmd = [sys.executable, checker,'--wifi-only','--require-wifi',d/'a',d/'b']
    for rx,tx,code in [(2700,1800,0),(2701,1800,1),(2700,1801,1),(0,1800,2)]:
        result = subprocess.run(cmd+['--min-rx-bytes',str(rx),'--min-tx-bytes',str(tx)],
                                capture_output=True,text=True)
        assert result.returncode == code
        if code < 2:
            output = json.loads(result.stdout)
            assert set(output)=={'seconds','wifi'} and output['wifi']['target_met'] == (code==0)
    (d/'b').write_text(''.join(f'{k}={v}\n' for k,v in one_pending.items()))
    result = subprocess.run(cmd+['--min-tx-bytes','239'],capture_output=True,text=True)
    assert result.returncode == 1 and not json.loads(result.stdout)['wifi']['target_met']
print('Wi-Fi: station/NCM swap, dual-stack, bracketed traffic, backlog, turnover, failures and byte goals passed')
