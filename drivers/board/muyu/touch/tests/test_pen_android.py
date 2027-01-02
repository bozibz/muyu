#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline getevent/HID replay. Pass the pen_android_host executable as argv[1].
Only aggregate results are printed. Raw records never enter the repository.
"""
import os
import re
import stat
import subprocess
import sys

MODELS = {'NVTCapacitivePenM80p': 0, 'NVTCapacitivePenP81c': 1}
KEYBOARD = 'Xiaomi Focus Pen Keyboard'
HID_NAMES = {KEYBOARD, 'Xiaomi Focus Pen Mouse', 'Xiaomi Focus Pen'}
KEYS = {'KEY_PAGEUP': 0x7004b, 'KEY_PAGEDOWN': 0x7004e, 'KEY_F19': 0x7006e}
AXES = ('ABS_X', 'ABS_Y', 'ABS_PRESSURE', 'ABS_TILT_X', 'ABS_TILT_Y', 'ABS_BRAKE')
EVENT = re.compile(r'\[\s*(\d{1,12})\.(\d{1,6})\]\s+/dev/input/event(\d+):\s+(\w+)\s+(\w+)\s+(\w+)\s*')
DEVICE = re.compile(r'add device \d+: /dev/input/event(\d+)')
NAME = re.compile(r'\s*name:\s+"([^"]+)"')
DESC = re.compile(r'-- /sys/class/input/event(\d+)/device/device/report_descriptor')


class InvalidCapture(ValueError):
    pass


def check(ok, reason):
    if not ok:
        raise InvalidCapture(reason)


def read_saved(path, limit):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, 'rb') as f:
        info = os.fstat(fd)
        check(stat.S_ISREG(info.st_mode) and 0 < info.st_size <= limit, 'expected a bounded regular file')
        data = f.read(limit + 1)
        check(len(data) == info.st_size, 'input changed during read')
    return data.decode('utf-8')


def hex_word(text):
    check(re.fullmatch(r'[a-fA-F0-9]{8}', text), 'invalid evdev word')
    n = int(text, 16)
    return n if n < (1 << 31) else n - (1 << 32)


def parse_events(text):
    # Only input names select the streams. Event node numbers vary on boots.
    names, state, last, packets, changed = {}, {}, {}, [], set()
    key_counts = {key: 0 for key in KEYS}
    held, scan, pending = set(), None, None
    for row in text.splitlines():
        if not row.strip():
            continue
        if m := DEVICE.fullmatch(row):
            check(pending is None and m[1] not in names, 'duplicate or incomplete registration')
            pending = m[1]
            continue
        if pending is not None:
            name = NAME.fullmatch(row)
            check(name, 'missing input name')
            check(name[1] not in MODELS or name[1] not in names.values(), 'ambiguous pen stream')
            names[pending] = name[1]
            pending = None
            continue
        event = EVENT.fullmatch(row)
        check(event, 'malformed getevent record')
        sec, frac, dev, kind, code, value = event.groups()
        check(dev in names, 'event before registration')
        name = names[dev]
        if name not in MODELS and name != KEYBOARD:
            continue
        timestamp = int(sec)*1000000 + int(frac.ljust(6, '0'))
        check(timestamp >= last.get(dev, 0), 'non-monotonic device timestamp')
        last[dev] = timestamp
        if kind == 'EV_SYN':
            check(code == 'SYN_REPORT' and hex_word(value) == 0, 'lost or invalid sync boundary')
            if name == KEYBOARD:
                check(scan is None, 'unpaired side-key scan')
                changed.discard(dev)
                continue
            sample = state.setdefault(dev, {})
            check('ABS_X' in sample and 'ABS_Y' in sample, 'missing initial pen position')
            values = [MODELS[name], timestamp, *(sample.get(key, 0) for key in AXES),
                      sample.get('BTN_DIGI', 0), sample.get('BTN_TOUCH', 0),
                      sample.get('ABS_DISTANCE', 0), sample.pop('updates', 0)]
            packets.append(' '.join(map(str, values)))
            check(len(packets) <= 200000, 'frame budget exhausted')
            changed.discard(dev)
            continue
        changed.add(dev)
        if name == KEYBOARD:
            if kind == 'EV_MSC' and code == 'MSC_SCAN':
                check(scan is None, 'unpaired side-key scan')
                scan = hex_word(value)
            elif kind == 'EV_KEY' and code in KEYS:
                check(scan is None or scan == KEYS[code], 'scan and key disagree')
                scan = None
                check(value in ('DOWN', 'UP', 'REPEAT'), 'invalid side-key event')
                if value == 'DOWN':
                    check(code not in held, 'repeated key down')
                    held.add(code)
                    key_counts[code] += 1
                else:
                    check(code in held, 'key without down')
                    if value == 'UP':
                        held.remove(code)
            else:
                raise InvalidCapture('unrecognized side-key report')
            continue
        sample = state.setdefault(dev, {})
        if kind == 'EV_ABS' and code in (*AXES, 'ABS_DISTANCE'):
            sample[code] = hex_word(value)
            if code in ('ABS_PRESSURE', 'ABS_BRAKE'):
                sample['updates'] = sample.get('updates', 0) | (1 if code == 'ABS_PRESSURE' else 2)
        elif kind == 'EV_KEY' and code in ('BTN_DIGI', 'BTN_TOUCH', 'BTN_JOYSTICK', 'KEY_WAKEUP'):
            check(value in ('DOWN', 'UP'), 'invalid digitizer key transition')
            sample[code] = int(value == 'DOWN')
        else:
            raise InvalidCapture('unrecognized pen event')
    check(pending is None and not changed and not held and scan is None and packets, 'incomplete or empty input')
    return names, '\n'.join(packets) + '\n', key_counts


def descriptor_layout(data):
    # Short HID items suffice for this fixture. Reject unsupported layouts
    # rather than claiming a pressure meaning from a generic usage.
    pos = depth = collections = 0
    current = [0, 0, 0]  # size, count, report id
    stack, lengths = [], {}
    while pos < len(data):
        prefix = data[pos]
        pos += 1
        n = (0, 1, 2, 4)[prefix & 3]
        check(prefix != 0xfe and pos+n <= len(data), 'truncated or unsupported HID item')
        v = int.from_bytes(data[pos:pos+n], 'little')
        pos += n
        tag = prefix & 0xfc
        if tag in (0x74, 0x94, 0x84):
            current[{0x74: 0, 0x94: 1, 0x84: 2}[tag]] = v
        elif tag == 0xa4:
            stack.append(current.copy())
        elif tag == 0xb4:
            check(stack, 'unbalanced HID stack')
            current = stack.pop()
        elif tag == 0xa0:
            collections += depth == 0
            depth += 1
        elif tag == 0xc0:
            check(depth, 'unbalanced HID collection')
            depth -= 1
        elif tag == 0x80:
            size, count, rid = current
            check(depth and 0 < rid <= 255 and 0 < size <= 64 and 0 < count <= 4096, 'invalid input layout')
            lengths[rid] = lengths.get(rid, 0) + size * count
    check(not stack and not depth and collections and lengths, 'incomplete HID descriptor')
    return collections, {i: (n+7)//8 for i, n in lengths.items()}


def parse_hid(text, names=None):
    records = {}
    selected = None
    for line in text.splitlines():
        if m := DESC.fullmatch(line):
            selected = m[1] if names is None or names.get(m[1]) in HID_NAMES else None
            if selected is not None:
                check(selected not in records, 'duplicate HID block')
                records[selected] = bytearray()
            continue
        if line.startswith('==='):
            selected = None
        if selected is None or not line.strip():
            continue
        m = re.fullmatch(r'([0-9a-fA-F]{8}): (.*)', line)
        check(m and int(m[1], 16) == len(records[selected]), 'bad HID dump offset')
        raw = m[2].split('  ', 1)[0]
        check(len(raw) <= 47 and all(re.fullmatch(r'(?:[0-9A-Fa-f]{2}){1,2}', group)
                                     for group in raw.split(' ')), 'bad HID dump')
        chunk = bytes.fromhex(raw)
        check(0 < len(chunk) <= 16 and len(records[selected])+len(chunk) <= 512, 'HID length out of range')
        records[selected].extend(chunk)
    check(records, 'missing associated HID reports')
    unique = {bytes(b) for b in records.values()}
    check(len(unique) == 1, 'ambiguous HID descriptors')
    data = unique.pop()
    count, reports = descriptor_layout(data)
    return f'copies={len(records)} bytes={len(data)} top_collections={count} input_bytes={sorted(reports.items())}'


def replay(exe, packets, expected=0):
    # The anonymous pipe carries per-frame input, never command-line arguments or files.
    result = subprocess.run([exe], text=True, input=packets, capture_output=True, timeout=30)
    check(result.returncode == expected, 'unexpected host replay result')
    return result.stdout


def self_test(exe):
    def event(t, key, value, dev=5):
        typ = 'SYN' if key.startswith('SYN') else 'ABS' if key.startswith('ABS') else 'MSC' if key == 'MSC_SCAN' else 'KEY'
        return f'[  1.{t:06}] /dev/input/event{dev}: EV_{typ} {key} {value}\n'
    def syn(t, dev=5):
        return event(t, 'SYN_REPORT', '00000000', dev)
    sample = ('add device 1: /dev/input/event5\n  name: "NVTCapacitivePenM80p"\n'
              'add device 2: /dev/input/event2\n  name: "Xiaomi Focus Pen Keyboard"\n')
    sample += event(1, 'ABS_X', '0000536f') + event(1, 'ABS_Y', '00007cff')
    sample += event(1, 'ABS_TILT_Y', 'ffffffc3') + event(1, 'BTN_DIGI', 'DOWN')
    sample += event(1, 'BTN_TOUCH', 'DOWN') + event(1, 'ABS_PRESSURE', '00001fff') + syn(1)
    sample += event(2, 'ABS_X', '00000000') + syn(2)
    sample += event(3, 'ABS_PRESSURE', '00000000') + syn(3)
    sample += event(4, 'BTN_TOUCH', 'UP') + event(4, 'BTN_DIGI', 'UP') + syn(4)
    sample += event(5, 'MSC_SCAN', '0007004b', 2) + event(5, 'KEY_PAGEUP', 'DOWN', 2) + syn(5, 2)
    sample += event(6, 'KEY_PAGEUP', 'UP', 2) + syn(6, 2)
    names, packets, keys = parse_events(sample)
    result = replay(exe, packets)
    check(keys['KEY_PAGEUP'] == 1 and 'frames=4 contact=2 hover=1 outside=1 down=1 up=1' in result and
          'tilt_clamped=4 peak=8191 zero_reports=1 zero_overrides=1' in result, 'M80p regression')
    pro = sample.replace('M80p', 'P81c').replace('00001fff', '00003fff')
    pro += event(5, 'ABS_BRAKE', '00000168') + event(5, 'BTN_DIGI', 'DOWN') + syn(5)
    result = replay(exe, parse_events(pro)[1])
    check('P81c frames=5' in result and 'peak=16383' in result and 'timeouts=1' in result and
          'brake_reports=1' in result, 'P81c regression')
    for bad in (sample.replace('SYN_REPORT', 'SYN_DROPPED', 1), sample.replace('M80p', 'other'),
                sample.replace('0007004b', '0007004e'), sample.rsplit('[', 1)[0],
                sample.replace('1.000003', '1.000001')):
        try:
            parse_events(bad)
        except ValueError:
            continue
        raise InvalidCapture('bad event sequence accepted')
    for bad in (sample.replace('00001fff', '00002000'), sample.replace('0000536f', '00005370'),
                sample.replace('ffffffc3', 'ffffff00'), pro.replace('00000168', '00000169')):
        replay(exe, parse_events(bad)[1], expected=1)
    hid = ('-- /sys/class/input/event2/device/device/report_descriptor\n'
           '00000000: a101 8505 7510 9504 8102 7508 9506 8102  ................\n'
           '00000010: c0  .\n')
    check('input_bytes=[(5, 14)]' in parse_hid(hid, names), 'HID payload regression')
    for bad in (hid.replace('00000010', '00000011'), hid.split('00000010')[0], hid.replace('event2', 'event5')):
        try:
            parse_hid(bad, names)
        except ValueError:
            continue
        raise InvalidCapture('bad descriptor accepted')
    print('Android pen synthetic replay M80p/P81c, incremental state, loss, side keys and HID lengths PASS')


def timing(exe, packets):
    # Pass relative clocks, proximity and tip state only. Matrix contents,
    # pressure and the BLE sampling ratio are independent synthetic inputs.
    by_model = {}
    for line in packets.splitlines():
        model, us, _, _, pressure, _, _, _, near, tip, distance, _ = map(int, line.split())
        origin, events = by_model.setdefault(model, (us, []))
        pressed = int(bool(near and tip and not distance and pressure))
        events.append(f'{us-origin+1000} {near} {pressed}\n')
    for _, events in by_model.values():
        r = subprocess.run([exe, '--timing'], text=True, input=''.join(events),
                           capture_output=True, timeout=180)
        check(not r.returncode and len(r.stdout.splitlines()) == 6, 'combined timing replay failed')
        print(r.stdout, end='')


def main(exe, wire=None):
    self_test(exe)
    names = None
    if path := os.environ.get('MUYU_PEN_ANDROID_EVENTS'):
        names, packets, counts = parse_events(read_saved(path, 16 << 20))
        print(replay(exe, packets), end='')
        if wire:
            timing(wire, packets)
        print('side-key pairs', *(f'{name}={n}' for name, n in counts.items()))
    if path := os.environ.get('MUYU_PEN_ANDROID_HID'):
        print('saved HID layout', parse_hid(read_saved(path, 1 << 20), names))
    if names is not None:
        print('Saved evdev replay checks decoded states only. SPI decoding and app delivery remain unverified.')


if __name__ == '__main__':
    try:
        check(len(sys.argv) in (2, 3), 'pass pen_android_host and optionally pen_wire_host')
        main(*sys.argv[1:])
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        # Avoid echoing paths, device identifiers, raw fields or touch coordinates.
        message = str(exc) if isinstance(exc, InvalidCapture) else 'invalid input or runner'
        raise SystemExit('Android pen replay failed, ' + message) from None
