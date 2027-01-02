#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Qualify passive Muyu counters, never infer external connectivity or call quality."""
import argparse
import json
from pathlib import Path
import re

VITAL = ('session', 'opened', 'tx', 'rx', 'txBytes', 'rxBytes', 'cleanRxBytes')
ERRORS = ('suspect', 'missing', 'partial', 'empty', 'oddPcm', 'invalidHeader', 'inconsistent')
VOICE_EPOCH = ('live', 'epoch', 'dropped', 'failed')
WIFI = ('rx_bytes','tx_bytes','rx_errors','tx_errors')
KEYBOARD = ('kb_frames','kb_probe_err','kb_mt_sent','kb_read_err','kb_write_err','kb_bad_frame','kb_mouse_sent',
            'kb_hid_err','kb_queries','kb_ack_timeout','kb_ack_reject')
TOUCH = ('touch_frames','touch_bad_hdr','touch_spi_irqs','touch_spi_fallbacks','touch_wdog_reloads',
         'touch_pen_frames','touch_pen_rel')
DP = ('dp_epoch','dp_notices','dp_cc','dp_mux','dp_pin','dp_lanes','dp_hpd','dp_last_irq')
FIELDS = {*KEYBOARD,*TOUCH,*DP,'kb_fw','touch_pen_cap','seconds','boot','flags','active','ipv4','ipv6','hci','sco_dropped','pen_input','pen_active','cover_attached',
          *WIFI, *('voice_'+k for k in VITAL+ERRORS+VOICE_EPOCH)}
WORDS = {'wifi': r'(?:en[0-9]{1,3}|unavailable|ambiguous)', 'voice': 'idle', 'cover_state': r'active|detached|disabled|probing|recovering|pogo-fault|transport-fault|over-current|rom-awaiting-fw|sleeping|fw-upload-failed|runtime-parked|absent-parked',
         'dp_state': r'stale|detached|awaiting-pan|non-dp|conflict|hpd-low|hpd-high|unknown',
         'dp_svid': r'[a-fA-F0-9]{4}'}

WIFI_PACKETS = WIFI + ('rx_packets', 'tx_packets')
WIFI_WINDOW = ('wifi_controller', 'wifi_interface', 'wifi_epoch', 'wifi_index')
WIFI_LOSS = ('tx_drops', 'rx_drops', 'enobufs', 'family_drops', 'send_down', 'send_size')
WIFI_TOTALS = ('queued', 'queued_data', 'posted', 'rx_submitted') + WIFI_LOSS
WIFI_DRIVER = WIFI_TOTALS + ('depth', 'pending_data')
WIFI_PREFIXES = ('wifi_', 'wifi_after_')
FIELDS.update(WIFI_PACKETS, WIFI_WINDOW, ('wifi_boot_usec', 'wifi_v', 'wifi_until'),
              (prefix + k for prefix in WIFI_PREFIXES for k in WIFI_DRIVER))
WORDS['wifi'] += '|unstable'


def parse(text):
    data = {}
    seen = set()
    for line in text.splitlines():
        k, sep, v = line.partition('=')
        if not sep or k in seen:
            raise ValueError('malformed or duplicate field')
        seen.add(k)
        if k in WORDS and re.fullmatch(WORDS[k],v):
            data[k] = v
        elif k in FIELDS and not v:
            continue
        elif k in FIELDS and re.fullmatch(r'\d{1,20}',v) and int(v) <= (1<<64)-1:
            data[k] = int(v)
        else:
            raise ValueError('outside the anonymous counter schema')
    if not data.get('boot') or data.get('seconds',0) < data['boot']:
        raise ValueError('missing boot or timestamp')
    return data


def delta(a,b,names):
    if not all(k in a and k in b for k in names):
        return {}
    if any(b[k] < a[k] for k in names):
        return {}
    return {k:b[k]-a[k] for k in names}


def wifi_brackets(a, b):
    """Bound the netstat read by two same-queue snapshots at each end."""
    points = [{k: x.get(prefix+k) for k in WIFI_DRIVER}
              for x in (a,b) for prefix in WIFI_PREFIXES]
    for q in points:
        if any(v is None or not 0 <= v < 2**32 for v in q.values()):
            return 'missing-driver-counters', {}
        # The software ring has at most 512 slots, one always empty.
        if (not 0 <= q['pending_data'] <= q['depth'] < 512 or
                (q['queued']-q['posted']-q['tx_drops']) % 2**32 != q['depth']):
            return 'inconsistent-queue', {}
    for start, end in zip(points, points[1:]):
        d = delta(start, end, WIFI_TOTALS)
        if not d:
            return 'driver-counter-reset', {}
        removed = d['queued_data'] + start['pending_data'] - end['pending_data']
        if d['queued_data'] > d['queued'] or not 0 <= removed <= d['posted']+d['tx_drops']:
            return 'inconsistent-queue', {}
    outer = delta(points[0], points[3], WIFI_TOTALS)
    inner = delta(points[1], points[2], WIFI_TOTALS)
    # Subtract even the final backlog. Draining only frames already queued
    # at A, or posting unrelated frames, cannot qualify a fresh transmission.
    inner['new_data_posted_min'] = max(0, inner['queued_data'] - points[2]['pending_data']
                                       - inner['tx_drops'])
    return None, dict(inner=inner, outer=outer)


def wifi_evidence(a, b):
    both = (a,b)
    r = dict(duplex_bytes=False, same_window=False, link_active=False,
             ip_configured=False, shared_ip_family=False, driver_duplex=False,
             application_tested=False, end_to_end_tested=False, radio_ack_tested=False)

    def result(status):
        r['status'] = status
        return r

    for state in ('unstable', 'ambiguous', 'unavailable'):
        if any(s.get('wifi', 'unavailable') == state for s in both):
            return result(state)
    if a.get('wifi') != b.get('wifi') or not re.fullmatch(r'en[0-9]{1,3}',a.get('wifi','')):
        return result('different-interface')
    r['link_active'] = all(s.get('active') == 1 and 0 <= s.get('flags',0) < 2**32 and
                           (s.get('flags',0)&3) == 3 for s in both)
    r['ip_configured'] = all(s.get('ipv4') == 1 or s.get('ipv6') == 1 for s in both)
    r['shared_ip_family'] = any(a.get(k) == b.get(k) == 1 for k in ('ipv4','ipv6'))
    if not r['link_active']:
        return result('link-inactive')
    if all('wifi_v' not in s for s in both):
        # Older captures cannot distinguish a new owner of the same BSD name.
        r['unverified_counts'] = delta(a,b,WIFI)
        return result('missing-window')
    if not all(s.get('wifi_v') == 1 and all(s.get(k,0)>0 for k in WIFI_WINDOW)
               and s['wifi_controller'] != s['wifi_interface'] and s['wifi_index'] < 2**32
               and s.get('ipv4') in (0,1) and s.get('ipv6') in (0,1)
               and 0 <= s.get('wifi_boot_usec',-1) < 1000000 for s in both):
        return result('incomplete-window')
    if a['wifi_boot_usec'] != b['wifi_boot_usec']:
        return result('different-boot')
    if a['wifi_controller'] != b['wifi_controller']:
        return result('different-controller')
    if a['wifi_interface'] != b['wifi_interface'] or a['wifi_index'] != b['wifi_index']:
        return result('different-interface')
    if a['wifi_epoch'] != b['wifi_epoch']:
        return result('queue-restarted')
    if (not all(0 <= s.get('wifi_until',0)-s['seconds'] <= 3 for s in both)
            or a['wifi_until'] >= b['seconds']):
        return result('stale-or-overlapping')
    r['same_window'] = True
    counts = delta(a,b,WIFI_PACKETS)
    if not counts:
        return result('missing-or-reset')
    r['counts'] = counts
    reason, bounds = wifi_brackets(a,b)
    if reason:
        return result(reason)
    r['driver'] = bounds
    inner, outer = bounds['inner'], bounds['outer']
    if (counts['rx_errors'] or counts['tx_errors'] or any(outer[k] for k in WIFI_LOSS)):
        return result('transport-errors')
    for side in ('rx','tx'):
        packets, size = counts[side+'_packets'], counts[side+'_bytes']
        if not 14*packets <= size <= 1600*packets:
            return result('inconsistent-frame-count')
    if not min(counts['rx_packets'], counts['tx_packets']):
        return result('no-duplex-traffic')
    if not min(inner['new_data_posted_min'], inner['rx_submitted']):
        return result('no-driver-progress')
    if not (inner['rx_submitted'] <= counts['rx_packets'] <= outer['rx_submitted'] and
            inner['queued_data'] <= counts['tx_packets'] <= outer['queued_data']):
        return result('unmatched-counters')
    r['driver_duplex'] = True
    # netstat can count output on admission. Discount up to one maximum
    # frame per pending or unbracketed packet when checking a byte goal.
    # Bounds refer to Ethernet frames, never application payload or ACKs.
    r['byte_floor'] = {}
    for side,n in (('rx',inner['rx_submitted']),('tx',inner['new_data_posted_min'])):
        unconfirmed = counts[side+'_packets'] - n
        r['byte_floor'][side] = max(14*n, counts[side+'_bytes'] - 1600*unconfirmed)
    if not r['ip_configured']:
        return result('no-ip')
    if not r['shared_ip_family']:
        return result('ip-family-changed')
    r['duplex_bytes'] = True
    return result('traffic-observed')


def dp_witness(sample):
    return (sample.get('dp_state') == 'hpd-high' and sample.get('dp_svid','').lower()=='ff01'
            and sample.get('dp_cc') in (1,2) and sample.get('dp_hpd')==1 and sample.get('dp_notices',0)>0
            and (sample.get('dp_mux'),sample.get('dp_pin'),sample.get('dp_lanes')) in
            ((2,3,4),(2,5,4),(3,4,2)))


def voice_link_status(a,b):
    # session spans overlapping synchronous links. With aggregate media
    # counters, TX on one headset plus RX on another is not duplex.
    fields = ['voice_'+k for k in VOICE_EPOCH]
    if a['voice_opened'] != b['voice_opened']:
        return 'different-link'
    if not any(k in x for k in fields for x in (a,b)):
        # Before live/epoch were published, one open in the entire session
        # was the only unambiguous case. Never downgrade a partial snapshot.
        return None if a['voice_opened']==1 else 'ambiguous-links'
    if not all(k in x for k in fields for x in (a,b)):
        return 'missing-or-reset'
    if any(x['voice_live']!=1 for x in (a,b)):
        return 'ambiguous-links'
    if not a['voice_epoch'] or a['voice_epoch'] != b['voice_epoch']:
        return 'different-link'
    changes=delta(a,b,['voice_dropped','voice_failed'])
    if not changes:
        return 'missing-or-reset'
    if any(changes.values()):
        return 'transport-errors'
    return None


def check(a,b):
    if a['boot'] != b['boot'] or not 1 <= b['seconds'] - a['seconds'] <= 3600:
        raise ValueError('different boot or invalid interval')
    wifi = wifi_evidence(a,b)
    # Packet counts by themselves prove neither audible media nor endpoint quality.
    bt = {'controller':b.get('hci'), 'status':'no-live-session', 'duplex_packets':False,
          'audio_quality_tested':False}
    if a.get('voice')=='idle' or b.get('voice')=='idle':
        bt['status']='idle'
    elif a.get('voice_session') and a.get('voice_session')==b.get('voice_session'):
        counters = ['voice_'+k for k in VITAL[2:]+ERRORS]+['sco_dropped']
        d = delta(a,b,counters)
        bt['counts']=d
        if not all(x.get('hci')==1 and x.get('voice_opened',0)>0 for x in (a,b)):
            bt['status']='inactive'
        elif not d or d['voice_cleanRxBytes']>d['voice_rxBytes'] or any(
                x['voice_cleanRxBytes']>x['voice_rxBytes'] for x in (a,b)):
            bt['status']='missing-or-reset'
        elif (reason := voice_link_status(a,b)):
            bt['status']=reason
        elif any(d['voice_'+k] for k in ERRORS) or d['sco_dropped'] or d['voice_cleanRxBytes']!=d['voice_rxBytes']:
            bt['status']='transport-errors'
        elif any(not (d['voice_'+k] <= d['voice_'+k+'Bytes'] <= 255*d['voice_'+k]) for k in ('rx','tx')):
            bt['status']='inconsistent-length'
        elif min(d['voice_'+k] for k in VITAL[2:])>0:
            bt.update(status='traffic-observed',duplex_packets=True)
        else:
            bt['status']='no-duplex-traffic'
    elif 'voice_session' in a or 'voice_session' in b:
        bt['status']='different-session'
    keys=delta(a,b,KEYBOARD)
    touches=delta(a,b,TOUCH)
    fixed=('dp_epoch','dp_cc','dp_svid','dp_mux','dp_pin','dp_lanes')
    dp_high=all(dp_witness(t) for t in (a,b)) and all(k in a and b.get(k)==a[k] for k in fixed)
    # Two observations do not prove continuous attachment, EDID, a working sink, or input quality.
    return dict(seconds=b['seconds']-a['seconds'],wifi=wifi,bluetooth=bt,
                cover=dict(state=b.get('cover_state'),attached=b.get('cover_attached'),counts=keys,
                    runtime_frames_observed=all(t.get('cover_attached')==1 and t.get('cover_state')=='active' for t in (a,b)) and
                    keys.get('kb_frames',0)>0 and not any(keys.get(k,0)for k in
                    ('kb_bad_frame','kb_hid_err','kb_read_err','kb_write_err'))),
                pen=dict(input=b.get('pen_input'),active=b.get('pen_active'),counts=touches,
                    sample_armed=b.get('touch_pen_cap'),stroke_tested=False),
                dp=dict(state=b.get('dp_state'),lanes=b.get('dp_lanes'),hpd=b.get('dp_hpd'),
                    notices=b.get('dp_notices'),matching_hpd=bool(dp_high and b['dp_notices']>=a['dp_notices']),
                    output_tested=False))


def self_test():
    a = dict(boot=1,seconds=10,wifi='en0',flags=3,active=1,ipv4=1,hci=1,sco_dropped=0,
             voice_session=4,voice_opened=1,**{k:0 for k in WIFI},**{'voice_'+k:0 for k in VITAL[2:]+ERRORS})
    b = dict(a,seconds=12,rx_bytes=100,tx_bytes=80,voice_tx=3,voice_rx=2,
             voice_txBytes=36,voice_rxBytes=24,voice_cleanRxBytes=24)
    for i,s in enumerate((a,b)):
        s.update(wifi_v=1, wifi_interface=5, wifi_controller=4, wifi_index=3, wifi_epoch=2,
                 wifi_boot_usec=0, wifi_until=s['seconds'], tx_packets=i, rx_packets=i, ipv6=0)
        for prefix in WIFI_PREFIXES:
            s.update({prefix+k: i if k in ('queued','posted','queued_data','rx_submitted') else 0
                      for k in WIFI_DRIVER})
    report = check(a,b)
    assert report['wifi']['duplex_bytes'] and report['bluetooth']['duplex_packets']
    for changed in (dict(wifi='en1'),dict(active=0),dict(flags=1),dict(ipv4=0),dict(rx_bytes=0)):
        assert not check(a,dict(b,**changed))['wifi']['duplex_bytes']
    for changed in (dict(voice_session=7),dict(voice_cleanRxBytes=23),dict(hci=0),dict(sco_dropped=1),dict(voice='idle'),
                    *({f'voice_{k}':1} for k in ERRORS)):
        assert not check(a,dict(b,**changed))['bluetooth']['duplex_packets']
    assert not check(dict(a,rx_bytes=101),b)['wifi']['duplex_bytes']
    for line in ('hci=1\nhci=2','voice_session=123x','other=5','wifi=eth0','tx_bytes=-1'):
        try:
            parse('seconds=10\nboot=1\n'+line)
        except ValueError:
            continue
        raise ValueError('bad record accepted')
    print('anonymous counters, link loss, duplex and fallback checks passed')


if __name__=='__main__':
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--self-test',action='store_true')
    ap.add_argument('--wifi-only',action='store_true',help='omit unrelated module results')
    ap.add_argument('--min-rx-bytes',type=int,default=1)
    ap.add_argument('--min-tx-bytes',type=int,default=1)
    ap.add_argument('--require-wifi',action='store_true',help='exit 1 unless both Wi-Fi byte targets are met')
    ap.add_argument('samples',nargs='*',type=Path)
    args=ap.parse_args()
    try:
        if args.self_test:
            self_test()
        elif len(args.samples)==2:
            if not all(0 < v < 2**64 for v in (args.min_rx_bytes,args.min_tx_bytes)):
                ap.error('positive 64-bit byte targets required')
            report = check(*(parse(p.read_text()) for p in args.samples))
            wifi = report['wifi']
            wifi['target_met'] = (wifi['duplex_bytes'] and wifi['byte_floor']['rx'] >= args.min_rx_bytes
                                  and wifi['byte_floor']['tx'] >= args.min_tx_bytes)
            wifi.update(min_rx_bytes=args.min_rx_bytes, min_tx_bytes=args.min_tx_bytes)
            if args.wifi_only:
                report = dict(seconds=report['seconds'],wifi=wifi)
            print(json.dumps(report,indent=2))
            if args.require_wifi and not wifi['target_met']:
                raise SystemExit(1)
        else:
            ap.error('two counter snapshots required')
    except (ValueError,OSError) as error:
        ap.error(str(error))
