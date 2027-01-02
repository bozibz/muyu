#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the isolated, observation-only native collection option."""
import ast
import json
import plistlib
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[2]
SUPPORT = ROOT/'tools'/'build-support'


class ProbeCollectionTests(unittest.TestCase):
    def test_selection_is_opt_in_and_keeps_normal_output_unchanged(self):
        linker = runpy.run_path(str(SUPPORT/'collection.py'))
        select = linker['module_selection']
        regular, suffix = select()
        self.assertEqual((regular, suffix), (linker['MODULES'], ''))
        probe, suffix = select(False, True)
        self.assertEqual(suffix, '-probes')
        self.assertEqual(probe, regular + ('MuyuCamera','PianoDp'))
        self.assertEqual(len(probe),len(set(probe)))
        self.assertEqual(select(), (regular,''))
        self.assertEqual(select(True), (regular,'-persistent'))
        with self.assertRaises(ValueError):
            select(True,True)

    def test_probe_objects_have_no_display_or_uvc_peer(self):
        p=SUPPORT/'drivers.py'
        code=ast.parse(p.read_text(),filename=str(p))
        defs=[d for d in code.body if isinstance(d,ast.FunctionDef) and d.name=='peripheral_probes']
        calls=[]
        def collect(name,sources,includes,*,defines,descriptor):
            calls.append(name)
            self.assertEqual(sources,[descriptor.parent/(name+'.cpp')])
            self.assertTrue(sources[0].is_file())
            self.assertIn('MUYU_PERIPHERAL_PROBE_ONLY=1',defines)
            desc=json.loads(descriptor.read_text())
            self.assertEqual(desc['name'],name)
            self.assertEqual(set(desc['personalities']),{name})
            self.assertEqual(desc['personalities'][name]['IOClass'],name)
            if name=='PianoDp':
                plist=plistlib.loads((descriptor.parent/'Info.plist').read_bytes())
                self.assertEqual(desc['personalities'],plist['IOKitPersonalities'])
                self.assertEqual(desc['libraries'],plist['OSBundleLibraries'])
        env=dict(compile_driver=collect,DRIVERS=ROOT/'drivers',INCLUDE=Path('include'))
        exec(compile(ast.Module(body=defs,type_ignores=[]),str(p),'exec'),env)
        env['peripheral_probes']()
        self.assertEqual(calls,['MuyuCamera','PianoDp'])


if __name__=='__main__':
    unittest.main()
