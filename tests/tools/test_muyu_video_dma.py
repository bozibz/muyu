#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The two video clients must independently match the board's DMA contract."""
from pathlib import Path
import runpy
import struct
import unittest

api = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/probe/check-muyu-video-dma.py'))
core = '/soc/qcom,vidc@aa00000'
smmu = '/soc/apps-smmu@15000000'
cb = core + '/non_secure_cb'
pix = core + '/non_secure_pixel_cb'


def cells(*values):
    return struct.pack('>' + str(len(values)) + 'I', *values)


def tree():
    return {
        core: {'compatible': b'qcom,cliffs-vidc\0', 'reg': cells(0xaa00000, 0xf0000),
               'interrupts': cells(0, 174, 4), 'status': b'okay\0'},
        smmu: {'compatible': b'qcom,qsmmu-v500\0', 'reg': cells(0x15000000, 0x100000),
               'phandle': cells(73), '#iommu-cells': cells(2), 'dma-coherent': b''},
        cb: {'compatible': b'qcom,vidc,cb-ns\0', 'iommus': cells(73, 0x1940, 0), 'dma-coherent': b''},
        pix: {'compatible': b'qcom,vidc,cb-ns-pxl\0', 'iommus': cells(73, 0x1947, 0), 'dma-coherent': b''},
    }


class VideoDMATests(unittest.TestCase):
    def test_verified_routes(self):
        r = api['check'](tree())
        self.assertEqual([t['stream'] for t in r['clients']], ['0x1940', '0x1947'])
        self.assertFalse(r['verified_by_device_test'])

    def test_provider_or_parent_cannot_substitute_for_clients(self):
        for path in (smmu, cb, pix):
            d = tree()
            d[core]['dma-coherent'] = b''
            d[path].pop('dma-coherent')
            with self.subTest(node=path), self.assertRaises(ValueError):
                api['check'](d)

    def test_wrong_mapping(self):
        for node, prop, value in [
            (pix, 'dma-coherent', cells(1)), (cb, 'dma-noncoherent', b''),
            (pix, 'iommus', cells(73, 0x1940, 0)), (cb, 'iommus', cells(77, 0x1940, 0)),
            (pix, 'iommus', cells(73, 0x1947, 1)), (smmu, '#iommu-cells', cells(1)),
            (core, 'status', b'disabled\0'), (core, 'interrupts', cells(0, 175, 4)),
            (pix, 'qcom,secure-context-bank', b''), (cb, 'status', b'disabled\0'),
            (pix, 'compatible', b'qcom,vidc,cb-ns\0'), (smmu, 'reg', b'\0'),
            (cb, 'phandle', cells(73)),
        ]:
            d = tree()
            d[node][prop] = value
            with self.subTest(path=node, key=prop), self.assertRaises(ValueError):
                api['check'](d)


if __name__ == '__main__':
    unittest.main()
