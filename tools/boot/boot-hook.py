#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Hook Stage 0 and BootShim onto an Android v4 boot.img, or build a standalone no-Android boot image.

Usage:
  boot-hook.py --android ANDROID_V4.img --stage0 STAGE0.bin --uefi UEFI_IMAGE -o OUT.img
  boot-hook.py --no-android --stage0 STAGE0.bin --uefi UEFI_IMAGE [--dtb DTB] -o OUT.img
  boot-hook.py --no-android --stage0 STAGE0.bin --uefi ESP_LOADER.img --bundle BOOT.BIN --boot-manager UniXNU.efi -o RAM.img

Both modes fill Stage 0's metadata block from boards/<board>/board.toml, align BootShim
to 2 MiB, and seal the output to the board's boot partition capacity with a deterministic
AVB SHA-256 hash footer (carrying over stock AVB properties and rollback metadata when
hooking an Android boot.img). Running boot-hook.py again on an already-hooked image
cleanly unhooks and produces byte-for-byte identical output for identical inputs.

With --bundle, the no-Android image is a development RAM image for `fastboot boot` only:
BootShim is followed by the Darwin bundle and the boot manager that boots it, unsealed
and at most 240 MiB.
"""
import argparse
import hashlib
import hmac
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import tomllib
import zlib

REPO = Path(__file__).resolve().parents[2]
DEFAULT_BOARD = REPO / 'boards/muyu/board.toml'
DEFAULT_AVBTOOL = REPO / 'tools/build-support/avbtool.py'

PAGE = 4096
SHIM_ALIGN = 2 << 20
BRANCH_LIMIT = 1 << 27
V4_HEADER_BYTES = 1584
STAGE0_LIMIT = 65536
STAGE0_META_MAGIC = b'STAGE0-META-V1\0\0'
STAGE0_META_BYTES = 272
STAGE0_BOOTARG_CAP = 64
STAGE0_STACK_BYTES = 8192
RAM_IMAGE_BYTES = 240 << 20
BUNDLE_HEADER = 16 + 1024  # struct boot_bundle: four sizes and the command line (boot/darwin/Handoff.h)
EMBEDDED_MANAGER_MAGIC = 0x4d42554e58696e55  # "UniXNUBM"
BOOT_VERSION_PROPS = ('com.android.build.boot.os_version', 'com.android.build.boot.security_patch')
SDAM_STOCK_DT_CELLS = {0x48, 0x58, *range(0x76, 0x7C), 0x9A, 0x9C, 0x9F, 0xA2}
# Bytes stock firmware may change across boots (0x55: clears bit 0; counters live in macos_nvram).
SDAM_RESERVED = SDAM_STOCK_DT_CELLS | {0x49, 0x4E, 0x55, *range(0x5A, 0x62), *range(0x66, 0x70), *range(0x72, 0x76), 0x7C, 0x7D}

# struct stage0_meta after the 16-byte magic (256 bytes total -> 272 with magic):
#   Q   stage0_offset
#   I   orig_code1
#   I   have_android
#   4Q  uefi_offset, uefi_size, orig_image_size, orig_kernel_size
#   7Q  spmi_core, spmi_cnfg, spmi_obsv, mailbox_base, splash_base, splash_size, spmi_chnl
#   3H  pon_ppid, gpio_ppid, sdam_ppid
#   7B11x sdam_offset, pon_power_bit, pon_vol_up_bit, pon_vol_down_bit, gpio_vol_up_bit, gpio_vol_down_bit, sdam_stage_offset
#   64s charger_args
#   64s recovery_args
META_TAIL = struct.Struct('<QII4Q7QHHH7B11x64s64s')
assert 16 + META_TAIL.size == STAGE0_META_BYTES


def fail(message):
    raise ValueError(message)


def need(condition, message):
    if not condition:
        fail(message)


def align(size, boundary=PAGE):
    return (size + boundary - 1) // boundary * boundary


def u32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def u64(data, offset):
    return struct.unpack_from('<Q', data, offset)[0]


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def read_regular(path, limit):
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    with os.fdopen(fd, 'rb') as handle:
        st = os.fstat(handle.fileno())
        need(stat.S_ISREG(st.st_mode), f'{path}: input must be a regular file')
        need(st.st_size <= limit, f'{path}: file size ({st.st_size}) exceeds limit ({limit})')
        data = handle.read(limit + 1)
        need(len(data) <= limit, f'{path}: input exceeds limit ({limit})')
        return data


def encode_bootarg_tokens(tokens, field_name):
    need(isinstance(tokens, list) and all(isinstance(t, str) and t and not any(c.isspace() for c in t) for t in tokens),
         f'{field_name}: expected a list of non-empty whitespace-free strings')
    joined = ' '.join(tokens).encode('ascii')
    need(len(joined) < STAGE0_BOOTARG_CAP,
         f'{field_name}: encoded tokens ({len(joined)} bytes) exceed {STAGE0_BOOTARG_CAP - 1} bytes')
    return joined.ljust(STAGE0_BOOTARG_CAP, b'\0')


def load_board_config(board_path, gop_path=None):
    raw = tomllib.loads(Path(board_path).read_text(encoding='utf-8'))
    boot = raw.get('boot', {})
    stage0 = boot.get('stage0')
    need(isinstance(stage0, dict), f'{board_path}: missing [boot.stage0] table')

    def pick(key):
        if key in stage0:
            return stage0[key]
        fail(f'{board_path}: missing {key} in [boot.stage0]')

    inp = raw.get('input')
    need(isinstance(inp, dict), f'{board_path}: missing [input] table')

    spmi_src = stage0 if 'spmi_core' in stage0 else raw.get('spmi')
    if isinstance(spmi_src, dict) and 'spmi_core' in spmi_src:
        spmi = (spmi_src['spmi_core'], spmi_src['spmi_cnfg'], spmi_src['spmi_obsv'], spmi_src['spmi_chnl'])
    elif isinstance(spmi_src, dict) and all(k in spmi_src for k in ('core', 'config', 'observer', 'channels')):
        spmi = (spmi_src['core'], spmi_src['config'], spmi_src['observer'], spmi_src['channels'])
    else:
        torch = raw.get('adt', {}).get('chosen', {}).get('erhai-torch', {}).get('u64', {})
        need(all(k in torch for k in ('spmi-core', 'spmi-config', 'spmi-observer', 'spmi-channels')),
             f'{board_path}: missing SPMI arbiter base addresses')
        spmi = (torch['spmi-core'], torch['spmi-config'], torch['spmi-observer'], torch['spmi-channels'])

    if 'splash_base' in stage0 and 'splash_size' in stage0:
        splash_base, splash_size = stage0['splash_base'], stage0['splash_size']
    else:
        gop_file = Path(gop_path) if gop_path else Path(board_path).parent / 'gop.toml'
        need(gop_file.is_file(), f'{gop_file}: missing GOP configuration for splash framebuffer')
        gop = tomllib.loads(gop_file.read_text(encoding='utf-8'))['arm-io']['gop-display']['u64']
        splash_base, splash_size = gop['framebuffer-base'], gop['framebuffer-size']

    mailbox_base = stage0['mailbox_base']
    need(isinstance(mailbox_base, int) and not isinstance(mailbox_base, bool),
         f'{board_path}: mailbox_base must be an integer')
    need(mailbox_base > 0 and mailbox_base % PAGE == 0,
         f'{board_path}: mailbox_base {mailbox_base:#x} must be non-zero and 4 KiB aligned')

    for entry in raw.get('sensors', {}).get('reserved', []):
        if len(entry) == 3 and entry[0] == 'cvp':
            cvp_base, cvp_size = entry[1], entry[2]
            need(cvp_base <= mailbox_base and mailbox_base + PAGE <= cvp_base + cvp_size,
                 f'{board_path}: mailbox_base {mailbox_base:#x} lies outside cvp ({cvp_base:#x}..{cvp_base + cvp_size:#x})')

    sdam_ppid = pick('sdam_ppid')
    need(isinstance(sdam_ppid, int) and not isinstance(sdam_ppid, bool) and 0 < sdam_ppid <= 0xFFF,
         f'{board_path}: sdam_ppid must be in 0x1..0xfff')
    sdam_offset = pick('sdam_offset')
    need(isinstance(sdam_offset, int) and not isinstance(sdam_offset, bool) and 0x45 <= sdam_offset <= 0x7E,
         f'{board_path}: sdam_offset {sdam_offset!r} must place 2 bytes inside 0x45..0x7f')
    need(not any(b in SDAM_RESERVED for b in range(sdam_offset, sdam_offset + 2)),
         f'{board_path}: sdam_offset {sdam_offset:#x}..{sdam_offset + 1:#x} overlaps reserved SDAM bytes')
    sdam_stage_offset = pick('sdam_stage_offset')
    need(isinstance(sdam_stage_offset, int) and not isinstance(sdam_stage_offset, bool) and 0x45 <= sdam_stage_offset <= 0x7E,
         f'{board_path}: sdam_stage_offset {sdam_stage_offset!r} must lie inside 0x45..0x7e for 2 bytes')
    stage_end = sdam_stage_offset + 1
    need(not any(b in SDAM_RESERVED for b in range(sdam_stage_offset, sdam_stage_offset + 2)),
         f'{board_path}: sdam_stage_offset {sdam_stage_offset:#x}..{stage_end:#x} overlaps reserved SDAM bytes')
    need(not (sdam_stage_offset < sdam_offset + 2 and sdam_offset < sdam_stage_offset + 2),
         f'{board_path}: sdam_stage_offset {sdam_stage_offset:#x}..{stage_end:#x} overlaps boot request {sdam_offset:#x}..{sdam_offset + 1:#x}')
    for label, offset, size in (
        ('sleep forensics', raw.get('sleep', {}).get('sdam_poll_offset'), 8),
        ('USB trace', raw.get('usb', {}).get('host', {}).get('trace_sdam_offset'), 4),
    ):
        if offset is None:
            continue
        need(type(offset) is int and 0x40 <= offset <= 0x80 - size,
             f'{board_path}: invalid {label} SDAM2 offset')
        for name, start, length in (('request', sdam_offset, 2), ('stage', sdam_stage_offset, 2)):
            need(offset + size <= start or start + length <= offset,
                 f'{board_path}: boot {name} overlaps {label} at {offset:#x}')
    rtc_off = raw.get('rtc', {}).get('sdam_offset')
    if rtc_off is not None:
        need(not (sdam_stage_offset < rtc_off + 4 and rtc_off < sdam_stage_offset + 2),
             f'{board_path}: sdam_stage_offset {sdam_stage_offset:#x}..{stage_end:#x} overlaps RTC offset {rtc_off:#x}..{rtc_off + 3:#x}')
    reboot_off = boot.get('menu', {}).get('reboot_reason_offset')
    if reboot_off is not None:
        need(not (sdam_stage_offset <= reboot_off < sdam_stage_offset + 2),
             f'{board_path}: sdam_stage_offset {sdam_stage_offset:#x}..{stage_end:#x} overlaps reboot_reason {reboot_off:#x}')
    intervals = [('request', sdam_offset, 2), ('stage', sdam_stage_offset, 2)]
    for label, offset, size in (('sleep forensics', raw.get('sleep', {}).get('sdam_poll_offset'), 8),
                                ('USB trace', raw.get('usb', {}).get('host', {}).get('trace_sdam_offset'), 4),
                                ('RTC', rtc_off, 4), ('reboot reason', reboot_off, 1)):
        if offset is not None:
            intervals.append((label, offset, size))
    for i, (left_name, left, left_size) in enumerate(intervals):
        for right_name, right, right_size in intervals[i + 1:]:
            need(left + left_size <= right or right + right_size <= left,
                 f'{board_path}: {left_name} SDAM range overlaps {right_name}')
    sdam_of_suffix = pick('sdam_of_suffix')
    need(isinstance(sdam_of_suffix, str) and sdam_of_suffix and not sdam_of_suffix.startswith('/')
         and not any(c.isspace() for c in sdam_of_suffix),
         f'{board_path}: sdam_of_suffix must be a non-empty relative OF path suffix')
    sdam_header_offset = pick('sdam_header_offset')
    need(isinstance(sdam_header_offset, int) and not isinstance(sdam_header_offset, bool)
         and 0x40 <= sdam_header_offset < 0x80,
         f'{board_path}: sdam_header_offset must be in 0x40..0x7f')
    sdam_header_value = pick('sdam_header_value')
    need(isinstance(sdam_header_value, int) and not isinstance(sdam_header_value, bool)
         and 0 <= sdam_header_value <= 0xFF,
         f'{board_path}: sdam_header_value must be a byte (0..0xff)')

    charger_args = encode_bootarg_tokens(stage0['charger_bootargs'], 'charger_bootargs')
    recovery_args = encode_bootarg_tokens(stage0['recovery_bootargs'], 'recovery_bootargs')

    return dict(
        kernel_load=pick('kernel_load'),
        initrd_top=pick('initrd_top'),
        dtb_window=pick('dtb_window'),
        boot_bytes=pick('boot_bytes'),
        spmi_core=spmi[0],
        spmi_cnfg=spmi[1],
        spmi_obsv=spmi[2],
        spmi_chnl=spmi[3],
        mailbox_base=mailbox_base,
        splash_base=splash_base,
        splash_size=splash_size,
        pon_ppid=inp['pon_ppid'],
        gpio_ppid=inp['gpio_ppid'],
        sdam_ppid=sdam_ppid,
        sdam_offset=sdam_offset,
        sdam_stage_offset=sdam_stage_offset,
        sdam_of_suffix=sdam_of_suffix,
        sdam_header_offset=sdam_header_offset,
        sdam_header_value=sdam_header_value,
        pon_power_bit=inp['pon_power_bit'],
        pon_vol_up_bit=inp['pon_vol_up_bit'],
        pon_vol_down_bit=inp['pon_vol_down_bit'],
        gpio_vol_up_bit=inp['gpio_vol_up_bit'],
        gpio_vol_down_bit=inp['gpio_vol_down_bit'],
        charger_args=charger_args,
        recovery_args=recovery_args,
    )


def validate_stage0_template(stage0):
    need(STAGE0_META_BYTES + STAGE0_STACK_BYTES < len(stage0) <= STAGE0_LIMIT and len(stage0) % 4 == 0,
         f'invalid stage0 binary length ({len(stage0)} bytes)')
    pos = stage0.find(STAGE0_META_MAGIC)
    need(pos >= 0 and stage0.find(STAGE0_META_MAGIC, pos + 1) < 0,
         'stage0 metadata marker not found exactly once')
    need(pos % 16 == 0, 'stage0 metadata block is not 16-byte aligned')
    need(pos + STAGE0_META_BYTES + STAGE0_STACK_BYTES <= len(stage0),
         'stage0 metadata or stack extends past the binary')
    need(not any(stage0[pos + 16:pos + STAGE0_META_BYTES]),
         'stage0 template metadata is already populated')
    stack_off = pos + STAGE0_META_BYTES
    need(not any(stage0[stack_off:stack_off + STAGE0_STACK_BYTES]),
         'stage0 stack region is non-zero')
    return pos


def parse_avb_footer(data):
    """Parse and digest-verify an AVB footer when present; return None if unsealed."""
    if len(data) < 64 or data[-64:-60] != b'AVBf':
        return None
    footer = data[-64:]
    _, _, orig_size, vb_off, vb_size = struct.unpack_from('>IIQQQ', footer, 4)
    need(0 < orig_size <= vb_off and 256 <= vb_size and vb_off + vb_size <= len(data) - 64,
         'invalid AVB footer bounds')
    vb = data[vb_off:vb_off + vb_size]
    need(vb[:4] == b'AVB0', 'AVB footer points to missing AVB0 header')
    fields = struct.unpack_from('>IIQQIQQQQQQQQQQQII', vb, 4)
    auth_size, aux_size, alg = fields[2], fields[3], fields[4]
    desc_off, desc_size = fields[13], fields[14]
    rollback, flags, rollback_loc = fields[15], fields[16], fields[17]
    need(256 + auth_size + aux_size <= vb_size, 'invalid AVB authentication/auxiliary bounds')
    need(desc_off + desc_size <= aux_size and desc_off % 8 == 0 and desc_size % 8 == 0,
         'invalid AVB descriptor table bounds')

    pos = 256 + auth_size + desc_off
    end = pos + desc_size
    props = {}
    partition_name = None
    while pos < end:
        need(end - pos >= 16, 'truncated AVB descriptor header')
        tag, num_bytes = struct.unpack_from('>QQ', vb, pos)
        pos += 16
        need(num_bytes % 8 == 0 and num_bytes <= end - pos, 'invalid AVB descriptor size')
        body = vb[pos:pos + num_bytes]
        pos += num_bytes
        if tag == 0:  # AvbPropertyDescriptor
            need(num_bytes >= 16, 'truncated AVB property descriptor')
            klen, vlen = struct.unpack_from('>QQ', body, 0)
            kend = 16 + klen
            vend = kend + 1 + vlen
            need(klen > 0 and vend < num_bytes and body[kend] == 0 and body[vend] == 0,
                 'malformed AVB property descriptor bounds')
            try:
                key = body[16:kend].decode('utf-8')
                val = body[kend + 1:vend].decode('utf-8')
            except UnicodeDecodeError as exc:
                fail(f'invalid UTF-8 in AVB property descriptor: {exc}')
            need('\0' not in key and '\0' not in val and ':' not in key,
                 f'invalid AVB property key {key!r}')
            if key in props:
                need(props[key] == val,
                     f'conflicting duplicate AVB property key {key!r}: {props[key]!r} != {val!r}')
            else:
                props[key] = val
        elif tag == 2:  # AvbHashDescriptor
            need(num_bytes >= 116 and partition_name is None, 'invalid or duplicate AVB hash descriptor')
            img_len = struct.unpack_from('>Q', body, 0)[0]
            hash_alg = body[8:40].split(b'\0', 1)[0].decode('ascii', errors='replace')
            nlen, slen, dlen = struct.unpack_from('>III', body, 40)
            nend = 116 + nlen
            send = nend + slen
            dend = send + dlen
            need(img_len == orig_size and nlen > 0 and dend <= num_bytes and hash_alg in ('sha256', 'sha512'),
                 'invalid AVB hash descriptor fields')
            try:
                partition_name = body[116:nend].decode('utf-8')
            except UnicodeDecodeError as exc:
                fail(f'invalid UTF-8 in AVB partition name: {exc}')
            hasher = hashlib.new(hash_alg, body[nend:send])
            need(dlen == hasher.digest_size, 'unexpected AVB digest length')
            hasher.update(memoryview(data)[:orig_size])
            need(hmac.compare_digest(hasher.digest(), body[send:dend]), 'AVB payload digest mismatch')

    need(partition_name == 'boot', f'expected AVB partition "boot", got {partition_name!r}')
    return dict(
        original_size=orig_size,
        partition_size=len(data),
        algorithm=alg,
        rollback_index=rollback,
        rollback_index_location=rollback_loc,
        flags=flags,
        props=props,
    )


def unhook_kernel(kernel):
    """If `kernel` already carries Stage 0, validate and return (have_android, orig_kernel, shim); else None."""
    pos = kernel.find(STAGE0_META_MAGIC)
    if pos < 0:
        return None
    need(kernel.find(STAGE0_META_MAGIC, pos + 1) < 0, 'corrupt image: multiple Stage 0 metadata markers')
    need(len(kernel) >= pos + STAGE0_META_BYTES and len(kernel) >= 64 and kernel[56:60] == b'ARMd',
         'corrupt Stage 0 hooked kernel image')
    fields = META_TAIL.unpack_from(kernel, pos + 16)
    stage0_off, orig_code1, have_android, uefi_off, uefi_size, orig_img_size, orig_kern_size = fields[:7]
    code1 = u32(kernel, 4)
    need(code1 >> 26 == 0b000101 and 4 + ((code1 & 0x03FFFFFF) << 2) == stage0_off,
         'hooked kernel code1 does not branch to stage0_offset')
    need(stage0_off <= pos and uefi_size > 0 and uefi_off + uefi_size <= len(kernel),
         'hooked kernel Stage 0 / UEFI bounds are invalid')
    shim = bytes(kernel[uefi_off:uefi_off + uefi_size])
    if not have_android:
        need(orig_code1 == 0 and orig_kern_size == 0, 'standalone Stage 0 image has unexpected Android fields')
        return 0, None, shim

    need(64 <= orig_kern_size <= orig_img_size <= stage0_off, 'invalid original Android kernel bounds in metadata')
    need(not any(kernel[orig_kern_size:stage0_off]), 'non-zero bytes between Android kernel and Stage 0')
    restored = bytearray(kernel[:orig_kern_size])
    struct.pack_into('<I', restored, 4, orig_code1)
    struct.pack_into('<Q', restored, 16, orig_img_size)
    need(STAGE0_META_MAGIC not in restored, 'restored Android kernel still contains Stage 0 marker')
    return 1, bytes(restored), shim


def inspect_hooked_boot(data):
    """Extract Stage 0 and BootShim metadata from a v2 or v4 boot image; return None if unhooked or non-v2/v4."""
    avb = parse_avb_footer(data)
    body = data[:avb['original_size']] if avb else data
    if len(body) < PAGE or body[:8] != b'ANDROID!':
        return None
    v2 = read_v2_boot(body)
    if v2 is not None:
        kernel = v2['kernel']
    elif u32(body, 40) == 4:
        kernel_size, ramdisk_size, _, header_size = struct.unpack_from('<4I', body, 8)
        need(header_size == V4_HEADER_BYTES, f'expected v4 header size {V4_HEADER_BYTES}, got {header_size}')
        sig_size = u32(body, V4_HEADER_BYTES - 4)
        end = PAGE + align(kernel_size) + align(ramdisk_size) + align(sig_size)
        need(end <= len(body), 'truncated Android v4 boot image sections')
        kernel = bytes(body[PAGE:PAGE + kernel_size])
        if kernel[:2] == b'\x1f\x8b':
            kernel = zlib.decompress(kernel, wbits=31)
    else:
        return None
    pos = kernel.find(STAGE0_META_MAGIC)
    if pos < 0:
        return None
    unhooked = unhook_kernel(kernel)
    fields = META_TAIL.unpack_from(kernel, pos + 16)
    stage0_off, orig_code1, have_android, uefi_off, uefi_size, orig_img_size, orig_kern_size = fields[:7]
    return dict(
        have_android=have_android,
        stage0_off=stage0_off,
        meta_pos_in_stage0=pos - stage0_off,
        orig_code1=orig_code1,
        uefi_off=uefi_off,
        uefi_size=uefi_size,
        orig_img_size=orig_img_size,
        orig_kern_size=orig_kern_size,
        stage0_region=bytes(kernel[stage0_off:uefi_off]),
        shim=unhooked[2],
    )


def matches_stage0_and_uefi(boot_data, *, stage0_path, uefi_path, board_path=DEFAULT_BOARD, gop_path=None):
    """Return (True, None) when boot_data carries this bundle's Stage 0, board parameters and BootShim UEFI."""
    try:
        info = inspect_hooked_boot(boot_data)
    except (ValueError, zlib.error) as exc:
        return False, f'boot_a is not a valid Stage 0 boot image: {exc}'
    if info is None:
        return False, 'boot_a does not carry the unified Stage 0 boot image'
    board = load_board_config(board_path, gop_path)
    stage0 = read_regular(stage0_path, STAGE0_LIMIT)
    meta_pos = validate_stage0_template(stage0)
    uefi = read_uefi_input(read_regular(uefi_path, board['boot_bytes']))
    if info['shim'] != uefi['shim']:
        return False, 'board UEFI in boot_a differs from this bundle'
    if info['meta_pos_in_stage0'] != meta_pos or len(info['stage0_region']) < len(stage0):
        return False, 'Stage 0 binary in boot_a differs from this bundle'
    expected_stage0 = pack_meta(
        stage0, meta_pos, board,
        stage0_off=info['stage0_off'],
        orig_code1=info['orig_code1'],
        have_android=info['have_android'],
        uefi_off=info['uefi_off'],
        uefi_size=info['uefi_size'],
        orig_img_size=info['orig_img_size'],
        orig_kern_size=info['orig_kern_size'],
    )
    if info['stage0_region'][:len(stage0)] != expected_stage0 or any(info['stage0_region'][len(stage0):]):
        return False, 'Stage 0 binary or board parameters in boot_a differ from this bundle'
    return True, None


def inspect_arm64_kernel(kernel, label='kernel'):
    need(len(kernel) >= 64 and kernel[56:60] == b'ARMd', f'{label}: not an uncompressed arm64 Image')
    code1, text_off, image_size, flags = struct.unpack_from('<IQQQ', kernel, 4)
    need((flags & 1) == 0, f'{label}: big-endian arm64 Image is unsupported')
    need(image_size >= len(kernel), f'{label}: image_size ({image_size:#x}) smaller than file ({len(kernel):#x})')
    return code1, text_off, image_size


def inspect_android_kernel(kernel):
    code1, _, image_size = inspect_arm64_kernel(kernel, 'Android kernel')
    need(code1 >> 26 == 0b000101, 'Android kernel code1 is not an unconditional branch to primary_entry')
    imm = code1 & 0x03FFFFFF
    if imm & 0x02000000:
        imm -= 0x04000000
    target = 4 + imm * 4
    need(64 <= target <= len(kernel) - 4, 'Android kernel primary_entry branch target outside kernel')
    return code1, image_size


def read_android_v4(data):
    avb = parse_avb_footer(data)
    body = data[:avb['original_size']] if avb else data
    need(len(body) >= PAGE and body[:8] == b'ANDROID!', 'not an Android boot image')
    version = u32(body, 40)
    need(version == 4, f'expected Android boot image header v4, got v{version}')
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from('<4I', body, 8)
    need(header_size == V4_HEADER_BYTES, f'expected v4 header size {V4_HEADER_BYTES}, got {header_size}')
    sig_size = u32(body, V4_HEADER_BYTES - 4)
    ramdisk_off = PAGE + align(kernel_size)
    end = ramdisk_off + align(ramdisk_size) + align(sig_size)
    need(end <= len(body), 'truncated Android v4 boot image sections')
    kernel = bytes(body[PAGE:PAGE + kernel_size])
    if kernel[:2] == b'\x1f\x8b':
        kernel = zlib.decompress(kernel, wbits=31)
    unhooked = unhook_kernel(kernel)
    if unhooked is not None:
        have_android, orig_kernel, _ = unhooked
        need(have_android == 1, 'cannot pass a no-Android image to --android')
        kernel = orig_kernel
    ramdisk = bytes(body[ramdisk_off:ramdisk_off + ramdisk_size])
    return dict(
        header=bytearray(body[:header_size]),
        kernel=kernel,
        ramdisk=ramdisk,
        os_version=os_version,
        avb=avb,
    )


def write_android_v4(header, kernel, ramdisk):
    hdr = bytearray(header)
    struct.pack_into('<I', hdr, 8, len(kernel))
    struct.pack_into('<I', hdr, V4_HEADER_BYTES - 4, 0)  # GKI boot signature does not cover hooked kernel
    out = bytearray(hdr) + bytes(PAGE - len(hdr))
    for section in (kernel, ramdisk):
        if section:
            out += section + bytes((-len(section)) % PAGE)
    return bytes(out)


def read_v2_boot(data):
    if len(data) < PAGE or data[:8] != b'ANDROID!' or u32(data, 40) != 2 or u32(data, 36) != PAGE:
        return None
    ksize, rsize, ssize = u32(data, 8), u32(data, 16), u32(data, 24)
    need(u32(data, 1644) == 1660, 'unexpected Android v2 header size')
    dsize, daddr = struct.unpack_from('<IQ', data, 1648)
    roff = PAGE + align(ksize)
    soff = roff + align(rsize)
    doff = soff + align(ssize)
    need(doff + align(dsize) <= len(data), 'truncated Android v2 boot image sections')
    cmdline = bytes(data[64:576]).partition(b'\0')[0]
    raw_kernel = bytes(data[PAGE:PAGE + ksize])
    dtb = bytes(data[doff:doff + dsize])
    compressed = raw_kernel[:2] == b'\x1f\x8b'
    if compressed:
        try:
            dec = zlib.decompressobj(wbits=31)
            raw_kernel = dec.decompress(raw_kernel) + dec.flush()
            if not dtb and dec.unused_data[:4] == b'\xd0\x0d\xfe\xed':
                dtb = dec.unused_data
        except zlib.error:
            return None
    return dict(
        kernel=raw_kernel,
        compressed=compressed,
        ramdisk=bytes(data[roff:roff + rsize]),
        second=bytes(data[soff:soff + ssize]),
        dtb=dtb,
        cmdline=cmdline,
        version=u32(data, 44),
        addresses=(u32(data, 12), u32(data, 20), u32(data, 32), daddr),
    )


def write_v2_boot(kernel, ramdisk, dtb, cmdline, version, addresses):
    need(len(cmdline) < 512, 'command line exceeds 511-byte Android v2 field')
    ka, ra, tags, da = addresses
    hdr = bytearray(PAGE)
    struct.pack_into('<8s10I', hdr, 0, b'ANDROID!', len(kernel), ka, len(ramdisk), ra, 0, 0, tags, PAGE, 2, version)
    hdr[64:64 + len(cmdline)] = cmdline
    digest = hashlib.sha1()
    for part in (kernel, ramdisk, b'', b'', dtb):
        digest.update(part)
        digest.update(struct.pack('<I', len(part)))
    hdr[576:596] = digest.digest()
    struct.pack_into('<IIQ', hdr, 1644, 1660, len(dtb), da)
    out = bytearray(hdr)
    for part in (kernel, ramdisk, dtb):
        if part:
            out += part + bytes((-len(part)) % PAGE)
    return bytes(out)


def read_uefi_input(data):
    """Extract BootShim (+ optional v2 container metadata) from v2, v4 or raw arm64 Image input."""
    avb = parse_avb_footer(data)
    body = data[:avb['original_size']] if avb else data
    v2 = read_v2_boot(body)
    if v2 is not None:
        need(not v2['ramdisk'] and not v2['second'], 'UEFI v2 input must not carry a ramdisk')
        shim = v2['kernel']
        unhooked = unhook_kernel(shim)
        if unhooked is not None:
            shim = unhooked[2]
        _, _, img_size = inspect_arm64_kernel(shim, 'BootShim')
        need(img_size == len(shim), 'BootShim image_size must match its byte length')
        return dict(shim=shim, dtb=v2['dtb'], version=v2['version'], addresses=v2['addresses'], avb=avb)

    if len(body) >= PAGE and body[:8] == b'ANDROID!' and u32(body, 40) == 4:
        ksize, rsize, osv, hsize = struct.unpack_from('<4I', body, 8)
        need(hsize == V4_HEADER_BYTES and rsize == 0 and PAGE + align(ksize) <= len(body),
             'invalid or ramdisk-bearing UEFI v4 image')
        shim = bytes(body[PAGE:PAGE + ksize])
        unhooked = unhook_kernel(shim)
        if unhooked is not None:
            shim = unhooked[2]
        inspect_arm64_kernel(shim, 'BootShim')
        # 0x2000000 -> 0x82000000 (mapped ABL_Boot1 0x81F20000..0x824A0000; avoids unmapped adsp_mhi_region 0x81F00000).
        return dict(shim=shim, dtb=b'', version=osv, addresses=(0x8000, 0x1000000, 0x100, 0x2000000), avb=avb)

    unhooked = unhook_kernel(body)
    shim = unhooked[2] if unhooked is not None else bytes(body)
    inspect_arm64_kernel(shim, 'BootShim')
    return dict(shim=shim, dtb=b'', version=0, addresses=(0x8000, 0x1000000, 0x100, 0x2000000), avb=avb)


def ensure_splash_dtb(dtb, base, size):
    """Ensure /reserved-memory/splash_region { label = "cont_splash_region"; reg = <base size>; } exists once."""
    magic, _, off_struct, off_strings, off_rsv, version, last, boot_cpu, size_strings, size_struct = \
        struct.unpack_from('>10I', dtb)
    need(magic == 0xD00DFEED and version >= 17 and off_rsv < off_struct < off_strings, 'unexpected FDT header')
    strings = bytearray(dtb[off_strings:off_strings + size_strings])

    def str_offset(name):
        needle = name.encode('ascii') + b'\0'
        at = 0
        while at < len(strings):
            end = strings.index(b'\0', at)
            if strings[at:end + 1] == needle:
                return at
            at = end + 1
        strings.extend(needle)
        return len(strings) - len(needle)

    pos, path, insert, cells, children = off_struct, [], None, {}, []
    while True:
        tag = struct.unpack_from('>I', dtb, pos)[0]
        if tag == 1:
            end = dtb.index(b'\0', pos + 4)
            path.append(dtb[pos + 4:end].decode('utf-8'))
            begin, pos = pos, align(end + 1, 4)
            if path[:2] == ['', 'reserved-memory'] and len(path) == 3:
                children.append(dict(name=path[2], begin=begin, properties=pos, reg=None, label=False))
            if path == ['', 'reserved-memory']:
                insert = 'after-properties'
        elif tag == 3:
            plen, koff = struct.unpack_from('>II', dtb, pos + 4)
            kname = bytes(strings[koff:strings.index(b'\0', koff)]).decode('utf-8')
            val = dtb[pos + 12:pos + 12 + plen]
            if path == ['', 'reserved-memory'] and kname in ('#address-cells', '#size-cells'):
                cells[kname] = val
            if path[:2] == ['', 'reserved-memory'] and len(path) == 3:
                children[-1]['reg' if kname == 'reg' else 'label' if kname == 'label' else 'other'] = val
            pos = align(pos + 12 + plen, 4)
        elif tag == 2:
            path.pop()
            pos += 4
        elif tag == 4:
            pos += 4
        elif tag == 9:
            break
        else:
            fail('invalid FDT structure token')
        if insert == 'after-properties' and struct.unpack_from('>I', dtb, pos)[0] not in (3, 4):
            insert = pos

    need(isinstance(insert, int), 'FDT has no /reserved-memory node')
    need(cells == {'#address-cells': struct.pack('>I', 2), '#size-cells': struct.pack('>I', 2)},
         '/reserved-memory does not use 2 address and 2 size cells')

    want = struct.pack('>QQ', base, size)
    hits = [c for c in children if c['name'] == 'splash_region' or (c['reg'] is not None and any(
        s < base + size and base < s + ln
        for s, ln in struct.iter_unpack('>QQ', c['reg'][:len(c['reg']) // 16 * 16])))]
    need(len(hits) <= 1 and all(c['reg'] == want for c in hits),
         'FDT reserves an overlapping splash framebuffer range inconsistently')

    def prop(name, val):
        return struct.pack('>III', 3, len(val), str_offset(name)) + val + bytes((-len(val)) % 4)

    node_head = struct.pack('>I', 1) + b'splash_region\0' + bytes((-len(b'splash_region\0')) % 4)
    label_prop = prop('label', b'cont_splash_region\0')
    if hits:
        hit = hits[0]
        if hit['name'] == 'splash_region' and hit['label']:
            return dtb
        body = dtb[off_struct:hit['begin']] + node_head + (b'' if hit['label'] else label_prop) + \
            dtb[hit['properties']:off_struct + size_struct]
    else:
        node = node_head + label_prop + prop('reg', want) + struct.pack('>I', 2)
        body = dtb[off_struct:insert] + node + dtb[insert:off_struct + size_struct]

    hdr = struct.pack('>10I', magic, 0, off_struct, off_struct + len(body), off_rsv, version, last,
                      boot_cpu, len(strings), len(body))
    out = bytearray(hdr + dtb[40:off_struct] + body + strings)
    struct.pack_into('>I', out, 4, len(out))
    return bytes(out)


def pack_meta(stage0, meta_pos, board, *, stage0_off, orig_code1, have_android, uefi_off, uefi_size,
              orig_img_size, orig_kern_size):
    buf = bytearray(stage0)
    META_TAIL.pack_into(
        buf, meta_pos + 16,
        stage0_off,
        orig_code1,
        have_android,
        uefi_off,
        uefi_size,
        orig_img_size,
        orig_kern_size,
        board['spmi_core'],
        board['spmi_cnfg'],
        board['spmi_obsv'],
        board['mailbox_base'],
        board['splash_base'],
        board['splash_size'],
        board['spmi_chnl'],
        board['pon_ppid'],
        board['gpio_ppid'],
        board['sdam_ppid'],
        board['sdam_offset'],
        board['pon_power_bit'],
        board['pon_vol_up_bit'],
        board['pon_vol_down_bit'],
        board['gpio_vol_up_bit'],
        board['gpio_vol_down_bit'],
        board['sdam_stage_offset'],
        board['charger_args'],
        board['recovery_args'],
    )
    return bytes(buf)


def compose_with_android(kernel, stage0, meta_pos, shim, board, ramdisk_len):
    orig_code1, orig_img_size = inspect_android_kernel(kernel)
    stage0_off = align(orig_img_size, PAGE)
    need(stage0_off - 4 < BRANCH_LIMIT, 'Stage 0 placement exceeds arm64 unconditional branch range')
    uefi_off = align(stage0_off + len(stage0), SHIM_ALIGN)
    end = uefi_off + len(shim)
    total_img_size = align(end, PAGE)
    window_limit = board['initrd_top'] - board['dtb_window'] - align(ramdisk_len, PAGE)
    need(board['kernel_load'] + total_img_size <= window_limit,
         f'combined kernel image ({total_img_size:#x}) overflows bootloader load window')

    populated = pack_meta(
        stage0, meta_pos, board,
        stage0_off=stage0_off,
        orig_code1=orig_code1,
        have_android=1,
        uefi_off=uefi_off,
        uefi_size=len(shim),
        orig_img_size=orig_img_size,
        orig_kern_size=len(kernel),
    )
    out = bytearray(end)
    out[:len(kernel)] = kernel
    out[stage0_off:stage0_off + len(populated)] = populated
    out[uefi_off:end] = shim
    struct.pack_into('<I', out, 4, 0x14000000 | ((stage0_off - 4) >> 2))
    struct.pack_into('<Q', out, 16, total_img_size)
    return bytes(out)


def compose_standalone(stage0, meta_pos, shim, board):
    stage0_off = PAGE
    uefi_off = align(stage0_off + len(stage0), SHIM_ALIGN)
    end = uefi_off + len(shim)
    total_img_size = align(end, PAGE)
    need(board['kernel_load'] + total_img_size <= board['initrd_top'] - board['dtb_window'],
         f'standalone kernel image ({total_img_size:#x}) overflows bootloader load window')

    populated = pack_meta(
        stage0, meta_pos, board,
        stage0_off=stage0_off,
        orig_code1=0,
        have_android=0,
        uefi_off=uefi_off,
        uefi_size=len(shim),
        orig_img_size=0,
        orig_kern_size=0,
    )
    out = bytearray(end)
    # Standard 64-byte arm64 Linux Image header: nop, b stage0, text_offset=0, image_size, flags=8, "ARMd".
    struct.pack_into('<IIQQQ', out, 0, 0xD503201F, 0x14000000 | ((stage0_off - 4) >> 2), 0, total_img_size, 0x8)
    out[56:60] = b'ARMd'
    out[stage0_off:stage0_off + len(populated)] = populated
    out[uefi_off:end] = shim
    return bytes(out)


def embed_bundle(shim, bundle, manager):
    """BootShim followed by BOOT.BIN and, at the next 8-byte boundary, UniXNU.efi behind its marker and byte count."""
    need(len(bundle) >= BUNDLE_HEADER and len(bundle) == BUNDLE_HEADER + sum(struct.unpack_from('<4I', bundle)),
         '--bundle: not a Darwin bundle (BOOT.BIN)')
    need(manager[:2] == b'MZ', '--boot-manager: not a PE image')
    out = bytearray(shim) + bundle + bytes(-len(bundle) % 8) + struct.pack('<QQ', EMBEDDED_MANAGER_MAGIC, len(manager))
    out += manager
    struct.pack_into('<Q', out, 16, len(out))
    return bytes(out)


def write_file(payload, output_path):
    output_path = Path(output_path)
    if os.path.lexists(output_path):
        need(stat.S_ISREG(os.lstat(output_path).st_mode), f'{output_path}: refusing to overwrite a symlink or non-regular file')
    output_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix='.boot-hook.', dir=output_path.parent)
    with os.fdopen(fd, 'wb') as handle:
        handle.write(payload)
    os.replace(tmp_name, output_path)


def seal_boot_image(payload, capacity, avb_meta, avbtool, output_path):
    need(len(payload) + (1 << 20) <= capacity,
         f'boot payload ({len(payload)} bytes) leaves insufficient room in boot_a ({capacity} bytes)')
    output_path = Path(output_path)
    if os.path.lexists(output_path):
        st = os.lstat(output_path)
        need(stat.S_ISREG(st.st_mode), f'{output_path}: refusing to overwrite a symlink or non-regular file')
    output_path.parent.mkdir(parents=True, exist_ok=True)

    rollback = avb_meta['rollback_index'] if avb_meta else 0
    location = avb_meta['rollback_index_location'] if avb_meta else 0
    flags = avb_meta['flags'] if avb_meta else 0
    props = avb_meta['props'] if avb_meta else {}

    salt_seed = bytearray(b'muyu-avb-salt\0boot\0')
    salt_seed += hashlib.sha256(payload).digest()
    for key in sorted(props):
        salt_seed += key.encode('utf-8') + b'\0' + props[key].encode('utf-8') + b'\0'
    salt = sha256_hex(salt_seed)

    cmd = [
        sys.executable, str(avbtool), 'add_hash_footer',
        '--partition_name', 'boot',
        '--partition_size', str(capacity),
        '--algorithm', 'NONE',
        '--hash_algorithm', 'sha256',
        '--salt', salt,
        '--rollback_index', str(rollback),
        '--rollback_index_location', str(location),
        '--flags', str(flags),
    ]
    for key in sorted(props):
        cmd.extend(['--prop', f'{key}:{props[key]}'])

    fd, tmp_name = tempfile.mkstemp(prefix='.boot-hook.', dir=output_path.parent)
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, 'wb') as handle:
            handle.write(payload)
        subprocess.run([*cmd, '--image', str(tmp_path)], check=True, capture_output=True, text=True)
        os.replace(tmp_path, output_path)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def hook_boot_image(*, android_path=None, no_android=False, stage0_path, uefi_path, output_path,
                    dtb_path=None, board_path=DEFAULT_BOARD, gop_path=None, avbtool_path=DEFAULT_AVBTOOL,
                    bundle_path=None, manager_path=None):
    need(bool(android_path) != bool(no_android), 'specify exactly one of --android or --no-android')
    need(bool(bundle_path) == bool(manager_path), '--bundle and --boot-manager go together')
    need(not (bundle_path and android_path), '--bundle builds a --no-android RAM image')
    board = load_board_config(board_path, gop_path)
    capacity = board['boot_bytes']

    stage0 = read_regular(stage0_path, STAGE0_LIMIT)
    meta_pos = validate_stage0_template(stage0)
    uefi = read_uefi_input(read_regular(uefi_path, capacity))
    shim = uefi['shim']
    need(len(shim) >= 64, 'BootShim payload is empty or invalid')

    if android_path:
        need(dtb_path is None, '--dtb cannot be combined with --android (Android uses vendor_boot + dtbo)')
        raw_android = read_regular(android_path, capacity)
        android = read_android_v4(raw_android)
        if android['avb'] is not None:
            need(android['avb']['partition_size'] == capacity,
                 f"Android AVB partition_size ({android['avb']['partition_size']}) != board boot_bytes ({capacity})")
        combined_kernel = compose_with_android(
            android['kernel'], stage0, meta_pos, shim, board, len(android['ramdisk']))
        payload = write_android_v4(android['header'], combined_kernel, android['ramdisk'])
        seal_boot_image(payload, capacity, android['avb'], avbtool_path, output_path)
        return output_path

    raw_dtb = read_regular(dtb_path, board['dtb_window']) if dtb_path else uefi['dtb']
    need(bool(raw_dtb), '--no-android requires a DTB in --uefi (Android v2 ESP loader) or via --dtb')
    dtb = ensure_splash_dtb(raw_dtb, board['splash_base'], board['splash_size'])
    need(len(dtb) <= board['dtb_window'], f'DTB ({len(dtb)} bytes) exceeds dtb_window ({board["dtb_window"]})')
    if bundle_path:
        shim = embed_bundle(shim, read_regular(bundle_path, RAM_IMAGE_BYTES), read_regular(manager_path, 16 << 20))
    standalone_kernel = compose_standalone(stage0, meta_pos, shim, board)
    payload = write_v2_boot(standalone_kernel, b'', dtb, b'', uefi['version'], uefi['addresses'])
    if bundle_path:
        need(len(payload) <= RAM_IMAGE_BYTES, f'RAM image ({len(payload)} bytes) exceeds {RAM_IMAGE_BYTES} bytes')
        write_file(payload, output_path)
        return output_path
    seal_boot_image(payload, capacity, None, avbtool_path, output_path)
    return output_path


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--android', type=Path, help='Android v4 boot.img to hook (fresh or already hooked)')
    mode.add_argument('--no-android', action='store_true', help='build a standalone Stage 0 + BootShim boot.img')
    parser.add_argument('--stage0', type=Path, required=True, help='Stage 0 flat binary (stage0.bin)')
    parser.add_argument('--uefi', type=Path, required=True, help='BootShim + UEFI image (v2/v4 or raw arm64 Image)')
    parser.add_argument('--dtb', type=Path, help='ABL DTB for --no-android when --uefi is a raw BootShim')
    parser.add_argument('--board', type=Path, default=DEFAULT_BOARD, help='board TOML (default: %(default)s)')
    parser.add_argument('--gop', type=Path, help='GOP TOML override (default: gop.toml beside --board)')
    parser.add_argument('--avbtool', type=Path, default=DEFAULT_AVBTOOL, help='avbtool.py (default: %(default)s)')
    parser.add_argument('--bundle', type=Path, help='--no-android: embed this BOOT.BIN for a development RAM image')
    parser.add_argument('--boot-manager', type=Path, help='with --bundle: the UniXNU.efi that boots it')
    parser.add_argument('-o', '--output', type=Path, required=True, help='boot.img path to write')
    args = parser.parse_args(argv)

    try:
        out = hook_boot_image(
            android_path=args.android,
            no_android=args.no_android,
            stage0_path=args.stage0,
            uefi_path=args.uefi,
            output_path=args.output,
            dtb_path=args.dtb,
            board_path=args.board,
            gop_path=args.gop,
            avbtool_path=args.avbtool,
            bundle_path=args.bundle,
            manager_path=args.boot_manager,
        )
        digest = sha256_hex(Path(out).read_bytes())
        print(f'{digest}  {out}')
    except subprocess.CalledProcessError as exc:
        detail = (exc.stderr or exc.stdout or str(exc)).strip()
        sys.exit(f'boot-hook: avbtool failed: {detail}')
    except (OSError, ValueError, KeyError) as exc:
        sys.exit(f'boot-hook: {exc}')


if __name__ == '__main__':
    main()
