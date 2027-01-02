# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inventory final APFS bytes, construct their trust cache, and gate boot payloads."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import uuid
import tomllib

import apfs_vm
from packed_ramdisk import regions


def prepare_scanner(work):
    work = Path(work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    project = Path(__file__).resolve().parents[1]
    if sys.platform == 'darwin':
        # The native helper builds its own scanner in a private directory.
        return None
    image = tomllib.loads((project / 'pins/kernel-build.lock.toml').read_text())['container']['image']
    subprocess.run(['docker', 'run', '--rm', '--platform', 'linux/amd64', '--network', 'none', '--user', f'{os.getuid()}:{os.getgid()}',
                    '--memory', '2g', '--cpus', '2', '-v', f'{project}:/project:ro', '-v', f'{work}:/work', image,
                    'gcc', '-O2', '-static', '/project/image/macho_inventory.c', '-o', '/work/macho-inventory'], check=True)
    return work / 'macho-inventory'


def inventory_records(path):
    records = []
    with Path(path).open('rb') as f:
        if f.read(8) != b'MACHINV1':
            raise ValueError(f'{path}: incomplete Mach-O inventory')
        while True:
            header = f.read(20)
            if len(header) != 20:
                raise ValueError(f'{path}: truncated inventory')
            length, cpu, sub, kind, size = struct.unpack('<5I', header)
            if not length:
                break
            name = f.read(length).decode('utf-8', 'surrogateescape')
            blob = f.read(size)
            if len(blob) != size:
                raise ValueError(f'{name}: truncated signature')
            directories = []
            if size:
                magic, total, count = struct.unpack_from('>III', blob)
                if magic != 0xfade0cc0 or total > size or 12 + count * 8 > total:
                    raise ValueError(f'{name}: invalid embedded signature')
                for i in range(count):
                    slot, at = struct.unpack_from('>II', blob, 12 + i * 8)
                    if at + 8 > total:
                        raise ValueError(f'{name}: invalid signature slot')
                    tag, n = struct.unpack_from('>II', blob, at)
                    if at + n > total:
                        raise ValueError(f'{name}: invalid signature length')
                    if tag != 0xfade0c02:
                        continue
                    if n < 44:
                        raise ValueError(f'{name}: short CodeDirectory')
                    algorithm = blob[at + 37]
                    page_shift = blob[at + 39]
                    if page_shift not in (0, 12, 14):
                        raise ValueError(f'{name}: unsupported CodeDirectory pageSize shift {page_shift}')
                    page_size = (1 << page_shift) if page_shift else 0
                    hashes = {1: 'sha1', 2: 'sha256', 3: 'sha256', 4: 'sha384'}
                    if algorithm not in hashes:
                        raise ValueError(f'{name}: unsupported CodeDirectory hash {algorithm}')
                    digest = hashlib.new(hashes[algorithm], blob[at:at+n]).digest()[:20]
                    directories.append((algorithm, digest.hex(), page_size))
            # XNU prefers full SHA-256 over truncated SHA-256, and SHA-384 over either.
            rank = {1: 1, 3: 2, 2: 3, 4: 4}
            best = max(directories, key=lambda d: rank[d[0]]) if directories else (0, None, None)
            records.append(dict(path=name, cpu=cpu, subtype=sub, filetype=kind, hash_type=best[0], cdhash=best[1], page_size=best[2]))
    return records


def root_stat(path):
    st = Path(path).stat()
    return [st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns]


def root_matches(inventory, root_image, *, binding=None):
    current = binding['root_stat'] if binding else root_stat(root_image)
    # Docker Desktop on macOS bind-mounts APFS files over VirtioFS, which
    # synthesizes Linux st_dev/st_ino while preserving size, mtime_ns and bytes.
    origin = inventory.get('root_platform', 'linux')
    if origin == sys.platform == 'linux':
        return inventory['root_stat'] == current
    if origin not in ('linux', 'darwin') or sys.platform not in ('linux', 'darwin'):
        return False
    stat_matches = (inventory['root_stat'] == current if origin == sys.platform
                    else inventory['root_stat'][2:4] == current[2:4])
    digest = inventory.get('root_sha256')
    return bool(digest and stat_matches
                and digest == (binding['root_sha256'] if binding else stable_digest(root_image)[1]))


def root_windows(path):
    with Path(path).open('rb') as f:
        h = f.read(4096)
    magic, version, count, total = struct.unpack_from('<8sIIQ', h)
    if magic != b'SHNGROOT' or version != 1 or count != 2 or total != Path(path).stat().st_size:
        raise ValueError('Expected the assembled OS/SystemOS root image')
    result = []
    for i in range(count):
        name, offset, size = struct.unpack_from('<32sQQ', h, 24 + 128*i)
        if offset + size > total:
            raise ValueError('Root window outside image')
        result.append((name.rstrip(b'\0').decode(), offset, size))
    return result


def file_sha256(path):
    if path is None:
        return None
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def input_stamp(st):
    return (st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns)


def stable_digest(path):
    with Path(path).open('rb') as stream:
        stamp = input_stamp(os.fstat(stream.fileno()))
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        require_stamp(path, stamp)
    return stamp, digest


def require_stamp(path, stamp):
    if input_stamp(Path(path).stat()) != stamp:
        raise ValueError(f'{path}: image changed while building its trust inventory')


def root_binding(root_image):
    if sys.platform == 'darwin':
        stamp, digest = stable_digest(root_image)
        return dict(root_stat=list(stamp[:4]), root_platform='darwin', root_sha256=digest)
    return dict(root_stat=root_stat(root_image), root_platform=sys.platform, root_sha256=None)


def write_inventory(path, record):
    with tempfile.NamedTemporaryFile(mode='w', dir=path.parent, delete=False) as stream:
        staged = Path(stream.name)
        try:
            stream.write(json.dumps(record, indent=2) + '\n')
            stream.close()
            staged.replace(path)
        finally:
            staged.unlink(missing_ok=True)


def scan(root_image, data_seed, work, scanner, root_inventory=None, project_image=None):
    if sys.platform == 'darwin' and scanner is not None:
        raise ValueError('--scanner is only supported by the Linux APFS guest')
    work = Path(work)
    work.mkdir(parents=True, exist_ok=True)
    if sys.platform == 'darwin':
        with tempfile.TemporaryDirectory(dir=work, prefix='.scan-') as folder:
            return _scan(root_image, data_seed, work, scanner, root_inventory, project_image, Path(folder))
    return _scan(root_image, data_seed, work, scanner, root_inventory, project_image, work)


def _scan(root_image, data_seed, work, scanner, root_inventory, project_image, scratch):
    packed = [('Data', data_seed)] + ([('Project', project_image)] if project_image else [])
    root = None
    if sys.platform == 'darwin':
        root_stamp, root_hash = stable_digest(root_image)
        binding = dict(root_stat=list(root_stamp[:4]), root_platform='darwin', root_sha256=root_hash)
        stamps = {root_image: root_stamp}
        packed_hashes = {}
        if root_inventory:
            root = json.loads(Path(root_inventory).read_text())
            if not root_matches(root, root_image, binding=binding):
                raise ValueError('Root image changed since the supplied inventory')
    unpacked = []
    for name, source in packed:
        target = scratch / f'scan-{name.lower()}.img'
        with Path(source).open('rb') as stream:
            if sys.platform == 'darwin':
                stamps[source] = input_stamp(os.fstat(stream.fileno()))
            blob = stream.read()
        if sys.platform == 'darwin':
            packed_hashes[name] = hashlib.sha256(blob).hexdigest()
        logical, extents = regions(blob)
        with target.open('wb') as f:
            f.truncate(logical)
            for offset, block in extents:
                f.seek(offset); f.write(block)
        unpacked.append(target)
    windows = [] if root_inventory else root_windows(root_image)
    labels = [name for name, _, _ in windows] + [name for name, _ in packed]
    outputs = [scratch / (name + '.inventory') for name in labels]
    if sys.platform == 'darwin':
        import apfs_macos
        targets = ([(root_image, (off, size), name) for name, off, size in windows]
                   + [(p, None, name) for p, (name, _) in zip(unpacked, packed)])
        try:
            apfs_macos.scan_images(targets, outputs, work / 'inventory.log')
        finally:
            for target in unpacked:
                target.unlink(missing_ok=True)
    else:
        disks = [(root_image, False) for _ in windows] + [(p, False) for p in unpacked]
        for p in outputs:
            with p.open('wb') as f:
                f.truncate(1024 << 20)
        count = len(disks)
        disks += [(p, True) for p in outputs]
        script = ''
        for i, name in enumerate(labels):
            mount = '/image/' + name
            script += f'mkdir -p {mount}\nmount -t apfs -o ro /dev/vd{chr(97+i)} {mount}\n'
            script += f'{apfs_vm.q(scanner)} {mount} > /dev/vd{chr(97+count+i)}\numount {mount}\n'
        original = apfs_vm._binaries
        apfs_vm._binaries = lambda: [*original(), Path(scanner)]
        try:
            tools = apfs_vm.Tools(work)
            guest = tools.work / ('guest-' + tools.release)
            if guest.is_dir():
                tools.kernel_image = guest / 'boot' / ('vmlinuz-' + tools.release)
            apfs_vm.job(tools, 'macho-inventory', script, disks, work / 'inventory.log',
                        timeout=1800, ranges={i: (off, size) for i, (_, off, size) in enumerate(windows)})
        finally:
            apfs_vm._binaries = original
            for target in unpacked:
                target.unlink(missing_ok=True)
    if sys.platform == 'darwin':
        for path, stamp in stamps.items():
            require_stamp(path, stamp)
        seed_hash = packed_hashes['Data']
        project_hash = packed_hashes.get('Project')
    else:
        binding = root_binding(root_image)
        seed_hash = file_sha256(data_seed)
        project_hash = file_sha256(project_image)
    records = [r for p in outputs for r in inventory_records(p)]
    if root_inventory:
        if root is None:
            root = json.loads(Path(root_inventory).read_text())
            if not root_matches(root, root_image):
                raise ValueError('Root image changed since the supplied inventory')
        records = root['records'] + records
    else:
        write_inventory(work / 'root-inventory.json', dict(**binding,
            records=[r for r in records if not r['path'].startswith(('/image/Data/', '/image/Project/'))]))
    inventory = dict(**binding, seed_sha256=seed_hash, project_sha256=project_hash, records=records)
    _, excluded = signable_records(records)
    write_inventory(work / 'non-user-executable.json', excluded)
    write_inventory(work / 'inventory.json', inventory)
    return inventory


def modules(blob):
    count, = struct.unpack_from('<I', blob)
    if count < 1 or 4 + 4*count > len(blob):
        raise ValueError('Invalid trust-cache module table')
    starts = struct.unpack_from(f'<{count}I', blob, 4)
    if starts[0] != 4 + 4*count or list(starts) != sorted(set(starts)):
        raise ValueError('Invalid trust-cache offsets')
    return [blob[a:b] for a, b in zip(starts, (*starts[1:], len(blob)))]


def trusted(blob):
    hashes = set()
    for module in modules(blob):
        version, _, count = struct.unpack_from('<I16sI', module)
        if version != 2 or len(module) != 24 + 24*count:
            raise ValueError('Expected version-2 trust cache')
        for i in range(count):
            at = 24 + 24*i
            hashes.add((module[at:at+20].hex(), module[at+20]))
    return hashes


def signable_records(records):
    # Inventory every slice. Unsigned GPU executables and boot-kernel images
    # have no AMFI CodeDirectory; do not manufacture a userspace hash for them.
    # A foreign unsigned FAT slice is not selected when a signed ARM64 slice
    # exists. An unsigned ARM64 userspace image always fails the gate.
    arm64 = {r['path'] for r in records if r['cpu'] == 0x100000c and r['cdhash']}
    checked, excluded = [], []
    for r in records:
        reason = None
        if not r['cdhash']:
            if r['cpu'] == 0x1000013 and r['filetype'] == 13:
                reason = 'MH_GPU_EXECUTE shader (GPU ISA)'
            elif r['path'].startswith('/image/OS/System/Library/Kernels/') and (r['subtype'] & 0x40000000 or r['cpu'] == 0x1000007):
                reason = 'boot kernel image (IMG4 authentication, no AMFI CodeDirectory)'
            elif r['cpu'] in (7, 0x1000007) and r['path'] in arm64:
                reason = 'unselected x86 FAT slice; signed ARM64 slice checked'
        if reason:
            excluded.append(dict(r, reason=reason))
        else:
            checked.append(r)
    return checked, excluded


def make_trust(records, base):
    records, _ = signable_records(records)
    missing = [r for r in records if not r['cdhash']]
    if missing:
        raise ValueError('Unsigned Mach-O files: ' + ', '.join(r['path'] for r in missing))
    entries = sorted({(r['cdhash'], r['hash_type']) for r in records} - trusted(base))
    raw = b''.join(bytes.fromhex(h) + bytes([t, 0, 0, 0]) for h, t in entries)
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, 'onepluspad-2pro-macos:' + hashlib.sha256(raw).hexdigest())
    own = struct.pack('<I16sI', 2, identifier.bytes, len(entries)) + raw
    layers = [own, *modules(base)]
    starts = []; at = 4 + 4*len(layers)
    for layer in layers:
        starts.append(at); at += len(layer)
    return struct.pack(f'<{len(layers)+1}I', len(layers), *starts) + b''.join(layers)


def payload(path):
    blob = Path(path).read_bytes()
    if blob.startswith(b'ANDROID!'):
        # A payload begins with four sizes and a 1024-byte command line, then an MH_FILESET KC.
        start = 0
        while True:
            pos = blob.find(b'\xcf\xfa\xed\xfe', start)
            if pos < 1040:
                if pos < 0: raise ValueError(f'{path}: no boot payload')
                start = pos + 4; continue
            if struct.unpack_from('<I', blob, pos+12)[0] == 12:
                sizes = struct.unpack_from('<4I', blob, pos-1040)
                if all(sizes) and pos-1040+1040+sum(sizes) <= len(blob):
                    blob = blob[pos-1040:]; break
            start = pos + 4
    sizes = struct.unpack_from('<4I', blob)
    parts = []; at = 1040
    for n in sizes:
        parts.append(blob[at:at+n]); at += n
    if at > len(blob) or len(parts[3]) != sizes[3]:
        raise ValueError(f'{path}: truncated payload')
    return parts


def gate(inventory, root_image, data_seed, images, project_image=None, min_pagesize=None):
    if not root_matches(inventory, root_image):
        raise ValueError('Root image changed after signing inventory')
    seed = Path(data_seed).read_bytes()
    project = Path(project_image).read_bytes() if project_image else b''
    if inventory['seed_sha256'] != hashlib.sha256(seed).hexdigest():
        raise ValueError('Data seed changed after signing inventory')
    if inventory.get('project_sha256') != (hashlib.sha256(project).hexdigest() if project_image else None):
        raise ValueError('Project image changed after signing inventory')
    embedded = seed + project
    records, excluded = signable_records(inventory['records'])
    if min_pagesize is not None:
        bad_ps = [r for r in records if r.get('page_size') not in (None, 0) and r['page_size'] < min_pagesize]
        if bad_ps:
            for r in bad_ps:
                print(f"BAD_PAGESIZE {r['path']}: page_size={r['page_size']} < {min_pagesize}")
            return False
    if images:
        print(f"Inventory: {len(inventory['records'])} Mach-O slices; {len(excluded)} non-user-executable slices recorded separately")
    failed = []
    for image in images:
        parts = payload(image)
        if parts[2] != embedded:
            raise ValueError(f'{image}: embedded Data or project image differs from the scanned ones')
        hashes = trusted(parts[3])
        absent = [r for r in records if (r['cdhash'], r['hash_type']) not in hashes]
        for r in absent:
            print(f"MISSING {image}: {r['path']} cpu={r['cpu']:#x} cdhash={r['cdhash'] or 'UNSIGNED'}")
        print(f"{'FAIL' if absent else 'PASS'} {image}: {len(records)} Mach-O slices, {len(absent)} missing")
        failed += absent
    return not failed


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--root-image', type=Path, required=True)
    p.add_argument('--data-seed', type=Path, required=True)
    p.add_argument('--project-image', type=Path, help='packed project image carried after the Data seed')
    p.add_argument('--work', type=Path)
    p.add_argument('--scanner', type=Path)
    p.add_argument('--inventory', type=Path, help='reuse a scan bound to the unchanged root image and Data seed')
    p.add_argument('--root-inventory', type=Path)
    p.add_argument('--write-trustcache', type=Path)
    p.add_argument('--base-trustcache', type=Path)
    p.add_argument('--boot-image', action='append', default=[], type=Path)
    p.add_argument('--min-pagesize', type=int, choices=(4096, 16384),
                   help='enforce minimum CodeDirectory.pageSize (0=unpaged allowed)')
    a = p.parse_args()
    if a.inventory:
        inventory = json.loads(a.inventory.read_text())
        if not gate(inventory, a.root_image, a.data_seed, [], a.project_image, min_pagesize=a.min_pagesize):
            raise SystemExit(1)
    else:
        if not a.work or (sys.platform != 'darwin' and not a.scanner):
            p.error('scanning requires --work, and --scanner for the Linux APFS guest')
        inventory = scan(a.root_image, a.data_seed, a.work, a.scanner, a.root_inventory, a.project_image)
    if a.write_trustcache:
        if not a.base_trustcache:
            p.error('--write-trustcache requires --base-trustcache')
        a.write_trustcache.write_bytes(make_trust(inventory['records'], a.base_trustcache.read_bytes()))
    if a.boot_image and not gate(inventory, a.root_image, a.data_seed, a.boot_image, a.project_image, min_pagesize=a.min_pagesize):
        raise SystemExit(1)

if __name__ == '__main__':
    main()
