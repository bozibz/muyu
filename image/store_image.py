# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Sparse store-image readers/writers and extent copy helpers (Python copy_file_range fallback + strict short-read checks)."""
import bisect
import errno
import os
from pathlib import Path
import stat
import struct

from packed_ramdisk import PAGE, data_ranges

MIB = 1 << 20
SPARSE_MAGIC = 0xed26ff3a
RAW = 0xcac1
DONT_CARE = 0xcac3
_COPY_FALLBACK_ERRNOS = frozenset({
    getattr(errno, name)
    for name in ('ENOSYS', 'EXDEV', 'EOPNOTSUPP', 'ENOTSUP', 'EINVAL')
    if hasattr(errno, name)
})


def bitmap_blocks(pages):
    """Number of 4 KiB bitmap blocks needed to track PAGES pages (1 bit per page)."""
    bits_per_block = PAGE * 8
    return (pages + bits_per_block - 1) // bits_per_block


def copy_into(source, disk, offset):
    """Copy the data regions of SOURCE into DISK at OFFSET; its holes stay holes (on a block device: are not written).

    Uses os.copy_file_range when available on regular target files, and falls back to bounded os.pread/os.pwrite loops
    on older Python builds lacking os.copy_file_range, on block devices, or when the filesystem declines copy_file_range.
    """
    size = Path(source).stat().st_size
    with open(source, 'rb') as src, open(disk, 'r+b') as dst:
        src_fd, dst_fd = src.fileno(), dst.fileno()
        copy_range = getattr(os, 'copy_file_range', None) if stat.S_ISREG(os.fstat(dst_fd).st_mode) else None
        for start, end in data_ranges(src, size):
            done = start
            while done < end:
                if copy_range is not None:
                    try:
                        copied = copy_range(src_fd, dst_fd, end - done, done, offset + done)
                    except OSError as exc:
                        if exc.errno in _COPY_FALLBACK_ERRNOS:
                            copy_range = None
                            continue
                        raise
                    if copied == 0:
                        raise OSError(f'{source}: unexpected EOF during copy_file_range at {done}')
                    done += copied
                else:
                    want = min(end - done, 4 * MIB)
                    chunk = os.pread(src_fd, want, done)
                    if not chunk:
                        raise OSError(f'{source}: short read at byte {done}')
                    written = os.pwrite(dst_fd, chunk, offset + done)
                    if written != len(chunk):
                        raise OSError(f'{disk}: short write at byte {offset + done}')
                    done += written


class PlainDisk:
    """A raw disk whose page 0 is at byte OFFSET of the file or device PATH."""

    def __init__(self, path, offset=0):
        self.handle = open(path, 'rb', buffering=0)
        self.offset = offset

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        if self.handle is not None:
            self.handle.close()
            self.handle = None

    def pages(self, page, count):
        data = os.pread(self.handle.fileno(), count * PAGE, self.offset + page * PAGE)
        if len(data) != count * PAGE:
            raise OSError(f'{self.handle.name}: short read at page {page} of the disk at {self.offset}')
        return data


class StoreImage:
    """An installation's Android sparse store image of a disk of PAGES pages: page i of the disk lives at partition block
    1 + bitmap_blocks(PAGES) + i; pages outside RAW chunks read as zeros. Short RAW reads raise OSError."""

    def __init__(self, path, pages):
        self.base = 1 + bitmap_blocks(pages)
        self.handle = open(path, 'rb')
        try:
            hdr = self.handle.read(28)
            if len(hdr) != 28:
                raise ValueError(f'{path}: truncated store image header')
            magic, major, _, file_header, chunk_header, block, _total, count, _ = struct.unpack('<IHHHHIIII', hdr)
            if (magic, major, file_header, chunk_header, block) != (SPARSE_MAGIC, 1, 28, 12, PAGE):
                raise ValueError(f'{path}: not a store image')
            self.starts, self.chunks = [], []
            cursor, offset = 0, 28
            for _ in range(count):
                ch = self.handle.read(12)
                if len(ch) != 12:
                    raise ValueError(f'{path}: truncated chunk header in store image')
                kind, _, blocks, size = struct.unpack('<HHII', ch)
                if kind == RAW:
                    if size != 12 + blocks * PAGE:
                        raise ValueError(f'{path}: invalid RAW chunk size {size} for {blocks} blocks')
                    self.starts.append(cursor)
                    self.chunks.append((blocks, offset + 12))
                elif kind == DONT_CARE:
                    if size != 12:
                        raise ValueError(f'{path}: invalid DONT_CARE chunk size {size}')
                else:
                    raise ValueError(f'{path}: chunk type {kind:#x} in a store image')
                offset += size
                self.handle.seek(offset)
                cursor += blocks
        except BaseException:
            self.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        if self.handle is not None:
            self.handle.close()
            self.handle = None

    def pages(self, page, count):
        """Read COUNT pages of the disk starting at page PAGE."""
        out = bytearray()
        block, end = self.base + page, self.base + page + count
        while block < end:
            i = bisect.bisect_right(self.starts, block) - 1
            if i >= 0 and block < self.starts[i] + self.chunks[i][0]:
                blocks, offset = self.chunks[i]
                n = min(end, self.starts[i] + blocks) - block
                self.handle.seek(offset + (block - self.starts[i]) * PAGE)
                data = self.handle.read(n * PAGE)
                if len(data) != n * PAGE:
                    raise OSError(f'{self.handle.name}: short read at block {block} of the store image')
                out += data
            else:
                n = min(end, self.starts[i + 1] if i + 1 < len(self.starts) else end) - block
                out += bytes(n * PAGE)
            block += n
        return bytes(out)


class SparseWriter:
    """Write an Android sparse image of a partition of BLOCKS 4 KiB blocks in increasing block order."""

    def __init__(self, path, blocks):
        self.out = open(path, 'xb')
        self.blocks = blocks
        self.out.write(bytes(28))
        self.cursor, self.chunks, self.run, self.run_start = 0, 0, [], None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, *_):
        if exc_type is None:
            self.close()
        elif self.out is not None:
            self.out.close()
            self.out = None

    def _flush(self):
        if self.run:
            if self.run_start > self.cursor:
                self.out.write(struct.pack('<HHII', DONT_CARE, 0, self.run_start - self.cursor, 12))
                self.chunks += 1
            self.out.write(struct.pack('<HHII', RAW, 0, len(self.run), 12 + len(self.run) * PAGE))
            self.out.write(b''.join(self.run))
            self.chunks += 1
            self.cursor = self.run_start + len(self.run)
            self.run = []

    def put(self, block, data):
        if len(data) != PAGE:
            raise ValueError(f'expected {PAGE}-byte block, got {len(data)}')
        if block < (self.run_start or 0) + len(self.run) or block >= self.blocks:
            raise ValueError(f'block {block} out of order in a sparse image')
        if self.run and block != self.run_start + len(self.run):
            self._flush()
        if not self.run:
            self.run_start = block
        self.run.append(data)

    def close(self):
        if self.out is None:
            return
        self._flush()
        if self.cursor < self.blocks:
            self.out.write(struct.pack('<HHII', DONT_CARE, 0, self.blocks - self.cursor, 12))
            self.chunks += 1
        self.out.seek(0)
        self.out.write(struct.pack('<IHHHHIIII', SPARSE_MAGIC, 1, 0, 28, 12, PAGE, self.blocks, self.chunks, 0))
        self.out.close()
        self.out = None
