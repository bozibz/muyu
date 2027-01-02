# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic only. Keep malformed timing and fallback data out of comparisons."""
import copy
import json
from pathlib import Path
import runpy
import tempfile

api=runpy.run_path(str(Path(__file__).resolve().parents[1]/'compare-workloads.py'))
def exercise():
    d=dict(version=1,kind='all',smoke=False,machine='arm64',os='synthetic',cpus=8,requested_math='default',
           device='simulated 735',driver_class='AdrenoDevice',bundle='org.muyu.TurnipMetal',
           columns=['encode_us','wall_us','gpu_us'])
    d['cpu']=[dict(case='astar128',workers=1,work=77258,unit='expanded_nodes',oracle='bfs',wall_us=[100]*15)]
    d['cpu']+=[dict(case='triad',workers=w,work=96*1024*1024,unit='bytes',oracle='full_array',
                   wall_us=[200]*15) for w in (1,2,4,8)]
    images=[dict(hash=f'{v:016x}',rgb_sum=[1000]*3,active_pixels=1000)for v in (10,11)]
    d['graphics']=[dict(case=name,steps=s,radius=r,blend=b,warmup=8,unit='points' if r else 'pixels',
                        work=65536 if r else 1048576,samples_us=[[1,2,None]]*32,images=copy.deepcopy(images))
                   for name,s,r,b in api['TASKS']]
    d['dense']=dict(backend='metal-compute',hmx_proven=False,shape=[64,256,256,256,128],oracle='double_per_layer',
                    seeds=[dict(seed=k,reference_hash=v,checked_per_dispatch=8192,work=10485760,warmup=4,
                                samples_us=[[1,4,3]]*16) for k,v in api['DENSE'].items()])
    with tempfile.TemporaryDirectory() as tmp:
        p=Path(tmp)/'fixture.json'
        def one(data):
            p.write_text(json.dumps(data))
            return api['group']([p])
        baseline=one(d)
        assert len(baseline['cases'])==17 and baseline['cases']['alu96']['gpu_us'] is None
        b=copy.deepcopy(d)
        b['graphics'][0]['images'][1]['hash']='3'*16
        pair=api['compare'](baseline,one(b))
        assert not pair['alu96']['comparable'] and pair['alu96']['throughput_pct'] is None
        assert pair['sfu96']['comparable'] and pair['sfu96']['throughput_pct']==0
        for keys,value in [
            (['smoke'],True),(['driver_class'],'wrong'),(['dense','hmx_proven'],True),
            (['dense','seeds',0,'reference_hash'],'not-a-hash'),(['cpu',2,'workers'],3),
            (['cpu',0,'work'],0),(['graphics',5,'steps'],5),(['graphics',3,'samples_us'],[[1,1,1]]),
            (['graphics',1,'samples_us',0,2],float('nan')),(['graphics',2,'samples_us',0,0],4),
            (['graphics',4,'images',0,'active_pixels'],2)]:
            changed=copy.deepcopy(d)
            item=changed
            for key in keys[:-1]:item=item[key]
            item[keys[-1]]=value
            try:one(changed)
            except ValueError:pass
            else:raise AssertionError(keys)
    print('Workload report validation: 17 cases and 11 rejection tests passed (synthetic)')


if __name__=='__main__':exercise()
