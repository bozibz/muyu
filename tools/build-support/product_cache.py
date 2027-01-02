#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Content-addressed shared product cache for build artifacts across output directories."""
import errno
import fcntl
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile

CACHE_FORMAT = 1
DEFAULT_KEEP = 2
_SPARSE_BLOCK = 4 * 1024 * 1024
_HEX = frozenset('0123456789abcdef')


def resolve(inputs):
    """Return the shared product cache directory under inputs (INPUTS/products)."""
    return Path(inputs).resolve() / 'products'


def _is_hex_key(name):
    return len(name) == 64 and all(ch in _HEX for ch in name)


def _remove_path(path):
    try:
        if path.is_symlink() or path.is_file():
            path.unlink()
        elif path.is_dir():
            shutil.rmtree(path)
    except OSError:
        pass


def _touch(path):
    try:
        os.utime(path, None)
    except OSError:
        pass


def _copy_sparse(src, dst):
    """Copy a file while preserving large zero holes."""
    size = src.stat().st_size
    zero = bytes(_SPARSE_BLOCK)
    with src.open('rb') as reader, dst.open('wb') as writer:
        while chunk := reader.read(_SPARSE_BLOCK):
            if len(chunk) == _SPARSE_BLOCK and chunk == zero:
                writer.seek(len(chunk), os.SEEK_CUR)
            elif chunk == bytes(len(chunk)):
                writer.seek(len(chunk), os.SEEK_CUR)
            else:
                writer.write(chunk)
        writer.truncate(size)


def _place_file(src, dst, *, hardlink=False, sparse=False, mode=None):
    """Atomically place src at dst, using a hard link when requested and on the same filesystem."""
    src, dst = Path(src), Path(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dst.parent, prefix='.stage-') as temp:
        staged = Path(temp) / dst.name
        linked = False
        if hardlink:
            try:
                os.link(src, staged)
                linked = True
            except OSError as error:
                if error.errno not in (errno.EXDEV, errno.EPERM, errno.EACCES, errno.EOPNOTSUPP, errno.EMLINK):
                    raise
        if not linked:
            if sparse:
                _copy_sparse(src, staged)
            else:
                shutil.copyfile(src, staged)
            if mode is not None:
                staged.chmod(mode)
            else:
                staged.chmod(src.stat().st_mode & 0o777)
        # A hard link aliases caller-owned bytes, including their inode mode.
        os.replace(staged, dst)


def _restore_dir(src_dir, dst_dir, *, hardlink=False, sparse=False, private=False):
    dst_dir = Path(dst_dir)
    dst_dir.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dst_dir.parent, prefix='.restore-') as temp:
        staged = Path(temp) / dst_dir.name
        staged.mkdir()
        for root, dirs, files in os.walk(src_dir):
            rel = Path(root).relative_to(src_dir)
            target_dir = staged if rel == Path('.') else staged / rel
            target_dir.mkdir(parents=True, exist_ok=True)
            for name in dirs:
                src_sub = Path(root) / name
                if src_sub.is_symlink():
                    (target_dir / name).symlink_to(os.readlink(src_sub))
                else:
                    (target_dir / name).mkdir(exist_ok=True)
            for name in files:
                src_file = Path(root) / name
                dst_file = target_dir / name
                if src_file.is_symlink():
                    dst_file.symlink_to(os.readlink(src_file))
                else:
                    raw_mode = src_file.stat().st_mode & 0o777
                    if hardlink:
                        mode = None
                    else:
                        exec_bit = 0o100 if (raw_mode & 0o111) else 0
                        mode = (0o600 | exec_bit) if private else (0o644 | (0o111 if exec_bit else 0))
                    _place_file(src_file, dst_file, hardlink=hardlink, sparse=sparse, mode=mode)
        if dst_dir.is_symlink() or dst_dir.is_file():
            dst_dir.unlink()
        elif dst_dir.is_dir():
            shutil.rmtree(dst_dir)
        staged.rename(dst_dir)


def _stage_dir(src_dir, dst_dir, manifest_files, rel_prefix, *, hardlink=False, sparse=False, private=False):
    dst_dir.mkdir(parents=True, exist_ok=True)
    for root, dirs, files in os.walk(src_dir):
        rel = Path(root).relative_to(src_dir)
        target_dir = dst_dir if rel == Path('.') else dst_dir / rel
        target_dir.mkdir(parents=True, exist_ok=True)
        for name in sorted(dirs):
            src_sub = Path(root) / name
            if src_sub.is_symlink():
                link_target = os.readlink(src_sub)
                (target_dir / name).symlink_to(link_target)
                key = (rel_prefix / rel / name).as_posix() if rel != Path('.') else (rel_prefix / name).as_posix()
                manifest_files[key] = {'type': 'symlink', 'target': link_target}
            else:
                (target_dir / name).mkdir(exist_ok=True)
        for name in sorted(files):
            src_file = Path(root) / name
            dst_file = target_dir / name
            key = (rel_prefix / rel / name).as_posix() if rel != Path('.') else (rel_prefix / name).as_posix()
            if src_file.is_symlink():
                link_target = os.readlink(src_file)
                dst_file.symlink_to(link_target)
                manifest_files[key] = {'type': 'symlink', 'target': link_target}
            else:
                st = src_file.stat()
                exec_bit = 0o100 if (st.st_mode & 0o111) else 0
                if hardlink:
                    cache_mode = None
                elif private:
                    cache_mode = 0o400 | exec_bit
                else:
                    cache_mode = 0o444 | (0o111 if exec_bit else 0)
                _place_file(src_file, dst_file, hardlink=hardlink, sparse=sparse, mode=cache_mode)
                manifest_files[key] = {'type': 'file', 'size': st.st_size, 'mode': st.st_mode & 0o777}


def _verify_entry(entry, expected_roots=()):
    marker = entry / '.complete'
    if not marker.is_file():
        return None
    try:
        manifest = json.loads(marker.read_text())
    except (OSError, ValueError):
        return None
    if manifest.get('format') != CACHE_FORMAT or not isinstance(manifest.get('files'), dict):
        return None
    try:
        for rel in expected_roots:
            if not (entry / rel).exists() and not (entry / rel).is_symlink():
                return None
        for rel, info in manifest['files'].items():
            path = entry / rel
            kind = info.get('type')
            if kind == 'symlink':
                if not path.is_symlink() or os.readlink(path) != info.get('target'):
                    return None
            elif kind == 'file':
                if path.is_symlink() or not path.is_file() or path.stat().st_size != info.get('size'):
                    return None
            else:
                return None
    except OSError:
        return None
    return manifest


def evict(cache_root, category, key):
    """Best-effort removal of a single cache entry."""
    _remove_path(Path(cache_root) / category / key)


def restore_tree(cache_root, category, key, mapping, *, hardlink_items=(), sparse_items=(), private=False):
    """Restore cached artifacts into destination paths.

    mapping: iterable of (cache_relative_name, destination_path).
    Returns the entry's metadata dict on hit, or None on miss.
    """
    entry = Path(cache_root) / category / key
    try:
        if not entry.exists() and not entry.is_symlink():
            return None
    except OSError:
        return None
    mapping = [(str(rel), Path(dst)) for rel, dst in mapping]
    manifest = _verify_entry(entry, expected_roots=[rel for rel, _ in mapping])
    if manifest is None:
        _remove_path(entry)
        return None
    _touch(entry / '.complete')
    hardlink_set = set(hardlink_items)
    sparse_set = set(sparse_items)
    try:
        for rel, dst in mapping:
            src = entry / rel
            use_link = rel in hardlink_set
            use_sparse = rel in sparse_set
            if src.is_dir() and not src.is_symlink():
                _restore_dir(src, dst, hardlink=use_link, sparse=use_sparse, private=private)
            elif src.is_symlink():
                dst.parent.mkdir(parents=True, exist_ok=True)
                if dst.exists() or dst.is_symlink():
                    dst.unlink()
                dst.symlink_to(os.readlink(src))
            else:
                info = manifest['files'].get(rel, {})
                orig_mode = info.get('mode', src.stat().st_mode & 0o777)
                if use_link:
                    mode = None
                else:
                    exec_bit = 0o100 if (orig_mode & 0o111) else 0
                    mode = (0o600 | exec_bit) if private else (0o644 | (0o111 if exec_bit else 0))
                _place_file(src, dst, hardlink=use_link, sparse=use_sparse, mode=mode)
    except FileNotFoundError:
        _remove_path(entry)
        return None
    return manifest.get('metadata', {})


def store_tree(cache_root, category, key, mapping, *, metadata=None, hardlink_items=(), sparse_items=(), private=False):
    """Best-effort atomic publish of built artifacts into the shared content-addressed cache."""
    cache_root = Path(cache_root)
    cat_dir = cache_root / category
    entry = cat_dir / key
    mapping = [(str(rel), Path(src)) for rel, src in mapping]
    expected_roots = [rel for rel, _ in mapping]
    staging = None
    lock_fd = None
    try:
        if entry.exists() or entry.is_symlink():
            if _verify_entry(entry, expected_roots=expected_roots) is not None:
                _touch(entry / '.complete')
                return True
            _remove_path(entry)
        if not cache_root.exists():
            cache_root.mkdir(parents=True, mode=0o700, exist_ok=True)
        cat_dir.mkdir(parents=True, exist_ok=True)
        staging = Path(tempfile.mkdtemp(dir=cat_dir, prefix=f'.tmp-{key[:12]}-'))
        lock_fd = os.open(staging, os.O_RDONLY)
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        hardlink_set = set(hardlink_items)
        sparse_set = set(sparse_items)
        manifest_files = {}
        for rel, src in mapping:
            dst = staging / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            use_link = rel in hardlink_set
            use_sparse = rel in sparse_set
            if src.is_dir() and not src.is_symlink():
                _stage_dir(src, dst, manifest_files, Path(rel), hardlink=use_link, sparse=use_sparse, private=private)
            elif src.is_symlink():
                link_target = os.readlink(src)
                dst.symlink_to(link_target)
                manifest_files[rel] = {'type': 'symlink', 'target': link_target}
            else:
                st = src.stat()
                exec_bit = 0o100 if (st.st_mode & 0o111) else 0
                if use_link:
                    cache_mode = None
                elif private:
                    cache_mode = 0o400 | exec_bit
                else:
                    cache_mode = 0o444 | (0o111 if exec_bit else 0)
                _place_file(src, dst, hardlink=use_link, sparse=use_sparse, mode=cache_mode)
                manifest_files[rel] = {'type': 'file', 'size': st.st_size, 'mode': st.st_mode & 0o777}
        manifest = {
            'format': CACHE_FORMAT,
            'category': category,
            'key': key,
            'files': manifest_files,
            'metadata': metadata or {},
        }
        (staging / '.complete').write_text(json.dumps(manifest, sort_keys=True, indent=2) + '\n')
        try:
            staging.rename(entry)
        except OSError as error:
            if error.errno in (errno.EEXIST, errno.ENOTEMPTY):
                if _verify_entry(entry, expected_roots=expected_roots) is not None:
                    _touch(entry / '.complete')
                    _remove_path(staging)
                    return True
                _remove_path(entry)
                staging.rename(entry)
            else:
                raise
        return True
    except OSError:
        if staging is not None:
            _remove_path(staging)
        return False
    except BaseException:
        if staging is not None:
            _remove_path(staging)
        raise
    finally:
        if lock_fd is not None:
            try:
                os.close(lock_fd)
            except OSError:
                pass


def _remove_stale_tmp(path):
    if path.is_symlink() or not path.is_dir():
        _remove_path(path)
        return
    fd = None
    try:
        fd = os.open(path, os.O_RDONLY)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        return
    except OSError:
        return
    try:
        _remove_path(path)
    finally:
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass


def _prune_dir(directory, keep):
    try:
        children = list(directory.iterdir())
    except OSError:
        return
    complete = []
    subcats = []
    for child in children:
        if child.name.startswith('.tmp-'):
            _remove_stale_tmp(child)
        elif child.is_symlink() or not child.is_dir():
            continue
        elif _is_hex_key(child.name) or (child / '.complete').is_file():
            marker = child / '.complete'
            if marker.is_file():
                try:
                    complete.append((marker.stat().st_mtime_ns, child.name, child))
                except OSError:
                    pass
            else:
                _remove_path(child)
        else:
            subcats.append(child)
    complete.sort(reverse=True)
    for _, _, stale in complete[keep:]:
        _remove_path(stale)
    for sub in subcats:
        _prune_dir(sub, keep)


def prune(cache_root, keep=DEFAULT_KEEP):
    """Best-effort retention: keep the newest `keep` entries per category and remove stale .tmp-* directories."""
    root = Path(cache_root)
    if not root.is_dir():
        return
    _prune_dir(root, max(1, int(keep)))


def hash_paths(state, repo, paths):
    """Deterministically hash files or directory trees relative to repo."""
    for path in paths:
        path = Path(path)
        items = [path] if path.is_file() else sorted(
            p for p in path.rglob('*')
            if p.is_file() and '__pycache__' not in p.parts and p.suffix != '.pyc'
        )
        for item in items:
            relative = item.relative_to(repo).as_posix()
            data = item.read_bytes()
            if sys.platform == 'linux' and relative in ('tools/build-support/rotate.py',
                                                        'tools/build-support/utilities.py'):
                # These recipes hash their own source. Keep the upstream Linux
                # keys by excluding only the two lines adding a Darwin input.
                data = data.replace(b"    if sys.platform == 'darwin':\n"
                                    b"        paths.append(PROJECT / 'tools/build-support/darling_macos.py')\n", b'', 1)
            state.update(relative.encode() + b'\0' + data + b'\0')
    return state
