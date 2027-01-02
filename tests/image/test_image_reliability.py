# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for image reliability fixes: apfs_vm.job() initramfs cleanup, StoreImage short-read rejection, copy_into fallback."""
import errno
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'image'))
import apfs_vm
import store_image


class _FakeTools:
    def __init__(self, work: Path):
        self.work = work / 'tools'
        self.work.mkdir(parents=True, exist_ok=True)
        self._kernel = work / 'vmlinuz'
        self._kernel.write_bytes(b'kernel')

    def kernel(self):
        return self._kernel


class _OsProxy:
    """Delegate attribute access to os while allowing copy_file_range to be omitted or overridden."""

    def __init__(self, *, has_copy_file_range=True, copy_file_range_fn=None):
        self._has_cfr = has_copy_file_range
        self._cfr_fn = copy_file_range_fn

    def __getattr__(self, name):
        if name == 'copy_file_range':
            if not self._has_cfr:
                raise AttributeError('module os has no attribute copy_file_range')
            return self._cfr_fn
        return getattr(os, name)


class ApfsVmJobCleanupTest(unittest.TestCase):
    def _fake_initramfs(self, _tools, _script, path):
        path.write_bytes(b'fake-initramfs')
        return path

    def test_job_unlinks_initramfs_on_success(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            tools = _FakeTools(work)
            disk = work / 'disk.img'
            disk.write_bytes(b'\0' * 4096)
            log = work / 'job.log'

            def fake_run(_cmd, **kwargs):
                kwargs['stdout'].write(f'booting\n{apfs_vm.OK}\n')
                return subprocess.CompletedProcess([], 0)

            with mock.patch.object(apfs_vm, 'initramfs', side_effect=self._fake_initramfs), \
                    mock.patch.object(apfs_vm.subprocess, 'run', side_effect=fake_run):
                text = apfs_vm.job(tools, 'okjob', 'true', [(disk, False)], log)
            self.assertIn(apfs_vm.OK, text)
            self.assertFalse((work / 'okjob.initramfs').exists())

    def test_job_unlinks_initramfs_on_invalid_disk(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            tools = _FakeTools(work)
            missing = work / 'does-not-exist.img'
            log = work / 'job.log'

            with mock.patch.object(apfs_vm, 'initramfs', side_effect=self._fake_initramfs):
                with self.assertRaisesRegex(apfs_vm.Failed, 'regular image files'):
                    apfs_vm.job(tools, 'baddisk', 'true', [(missing, False)], log)
            self.assertFalse((work / 'baddisk.initramfs').exists())

    def test_job_unlinks_initramfs_on_timeout(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            tools = _FakeTools(work)
            disk = work / 'disk.img'
            disk.write_bytes(b'\0' * 4096)
            log = work / 'job.log'

            with mock.patch.object(apfs_vm, 'initramfs', side_effect=self._fake_initramfs), \
                    mock.patch.object(apfs_vm.subprocess, 'run', side_effect=subprocess.TimeoutExpired('qemu', 5)):
                with self.assertRaisesRegex(apfs_vm.Failed, 'no result in 5 s'):
                    apfs_vm.job(tools, 'timeoutjob', 'true', [(disk, False)], log, timeout=5)
            self.assertFalse((work / 'timeoutjob.initramfs').exists())


class StoreImageTest(unittest.TestCase):
    def test_store_image_intact_and_truncated_raw_read(self):
        page = store_image.PAGE
        total_pages = 4
        base = 1 + store_image.bitmap_blocks(total_pages)
        total_blocks = base + total_pages
        p0 = bytes([0x11]) * page
        p2 = bytes([0x22]) * page
        p3 = bytes([0x33]) * page

        with tempfile.TemporaryDirectory() as tmp:
            img = Path(tmp) / 'store.simg'
            # Place RAW chunks through the final block so there is no trailing DONT_CARE chunk.
            with store_image.SparseWriter(img, total_blocks) as w:
                w.put(base + 0, p0)
                w.put(base + 2, p2)
                w.put(base + 3, p3)

            with store_image.StoreImage(img, total_pages) as reader:
                self.assertEqual(reader.pages(0, 1), p0)
                self.assertEqual(reader.pages(1, 1), bytes(page))
                self.assertEqual(reader.pages(0, 4), p0 + bytes(page) + p2 + p3)

            # Truncate the final RAW chunk payload so reading page 3 hits a short read and raises OSError.
            raw_bytes = img.read_bytes()
            trunc = Path(tmp) / 'store-trunc.simg'
            trunc.write_bytes(raw_bytes[:-100])
            with store_image.StoreImage(trunc, total_pages) as reader:
                self.assertEqual(reader.pages(0, 1), p0)
                self.assertEqual(reader.pages(1, 1), bytes(page))
                with self.assertRaisesRegex(OSError, 'short read at block'):
                    reader.pages(2, 2)

    def test_store_image_rejects_bad_header_and_unknown_chunk(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / 'bad.simg'
            bad.write_bytes(b'NOT-A-SPARSE-IMAGE' * 4)
            with self.assertRaisesRegex(ValueError, 'not a store image'):
                store_image.StoreImage(bad, 8)

            # Header claiming an unsupported FILL (0xcac2) chunk.
            fill = Path(tmp) / 'fill.simg'
            hdr = struct.pack('<IHHHHIIII', store_image.SPARSE_MAGIC, 1, 0, 28, 12, store_image.PAGE, 4, 1, 0)
            chunk = struct.pack('<HHII', 0xcac2, 0, 1, 16) + b'\0\0\0\0'
            fill.write_bytes(hdr + chunk)
            with self.assertRaisesRegex(ValueError, 'chunk type'):
                store_image.StoreImage(fill, 4)


class CopyIntoFallbackTest(unittest.TestCase):
    def _make_sparse_source(self, path: Path):
        page = store_image.PAGE
        with path.open('wb') as f:
            f.truncate(6 * page)
            f.seek(0)
            f.write(b'A' * page)
            f.seek(4 * page)
            f.write(b'B' * page)

    def test_copy_into_without_copy_file_range_attribute(self):
        page = store_image.PAGE
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'src.img'
            dst = Path(tmp) / 'dst.img'
            self._make_sparse_source(src)
            dst.write_bytes(bytes(10 * page))

            with mock.patch.object(store_image, 'os', _OsProxy(has_copy_file_range=False)):
                store_image.copy_into(src, dst, 2 * page)

            with store_image.PlainDisk(dst, 2 * page) as d:
                self.assertEqual(d.pages(0, 1), b'A' * page)
                self.assertEqual(d.pages(1, 3), bytes(3 * page))
                self.assertEqual(d.pages(4, 1), b'B' * page)
                self.assertEqual(d.pages(5, 1), bytes(page))

    def test_copy_into_falls_back_on_enosys_copy_file_range(self):
        page = store_image.PAGE
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'src.img'
            dst = Path(tmp) / 'dst.img'
            self._make_sparse_source(src)
            dst.write_bytes(bytes(8 * page))

            calls = []
            def fake_cfr(*_args):
                calls.append(1)
                raise OSError(errno.ENOSYS, 'not implemented')

            with mock.patch.object(store_image, 'os', _OsProxy(has_copy_file_range=True, copy_file_range_fn=fake_cfr)):
                store_image.copy_into(src, dst, page)

            # Should try copy_file_range once, then permanently fall back to pread/pwrite.
            self.assertEqual(len(calls), 1)
            with store_image.PlainDisk(dst, page) as d:
                self.assertEqual(d.pages(0, 1), b'A' * page)
                self.assertEqual(d.pages(4, 1), b'B' * page)

    def test_copy_into_uses_copy_file_range_when_supported(self):
        page = store_image.PAGE
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'src.img'
            dst = Path(tmp) / 'dst.img'
            self._make_sparse_source(src)
            dst.write_bytes(bytes(8 * page))

            calls = []
            def fake_cfr(src_fd, dst_fd, count, src_off, dst_off):
                calls.append((count, src_off, dst_off))
                data = os.pread(src_fd, count, src_off)
                return os.pwrite(dst_fd, data, dst_off)

            with mock.patch.object(store_image, 'os', _OsProxy(has_copy_file_range=True, copy_file_range_fn=fake_cfr)):
                store_image.copy_into(src, dst, page)

            self.assertGreaterEqual(len(calls), 1)
            with store_image.PlainDisk(dst, page) as d:
                self.assertEqual(d.pages(0, 1), b'A' * page)
                self.assertEqual(d.pages(4, 1), b'B' * page)


if __name__ == '__main__':
    unittest.main()
