#!/usr/bin/env python3
"""Prepare the diagnostic build from the exact successful firmware evidence."""
import argparse, hashlib, importlib.util, json, pathlib, re
p=argparse.ArgumentParser(); p.add_argument('--openwrt',type=pathlib.Path,required=True); p.add_argument('--baseline',type=pathlib.Path,required=True); a=p.parse_args()
root=a.openwrt.resolve(); base=a.baseline.resolve()
config=base/'evidence/final.config'; source=base/'evidence/source.json'
assert hashlib.sha256(config.read_bytes()).hexdigest()=='1f68289adf63c80ce2fb263d53eef2316ad628270ece683e5f6b36e63fd41ec3', 'Unexpected baseline full config'
record=json.loads(source.read_text())
assert record['openwrt_commit']=='d92c331f0666b57ecf1e53d88d1c5ca48c9101ff'
assert record['fxs_commit']=='aaf9adfd00a1fc0f3b5dbd608791d79a2ff02f93'
spec=importlib.util.spec_from_file_location('prepare',pathlib.Path(__file__).with_name('prepare.py')); module=importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
original_pin=module.pin_feed

def pin_all_feeds(text):
    result=[]; seen=set()
    for line in original_pin(text).splitlines():
        fields=line.split()
        if fields and fields[0].startswith('src-git'):
            assert len(fields)==3 and fields[1] in record['feeds'], 'Unrecorded feed'
            name=fields[1]; sha=record['feeds'][name]['commit']; assert re.fullmatch('[0-9a-f]{40}',sha)
            url=re.split(r'[;^]',fields[2])[0]
            line=f'src-git-full {name} {url}^{sha}'; seen.add(name)
        result.append(line)
    assert seen==set(record['feeds']), 'Missing baseline feed'
    return '\n'.join(result)+'\n'

module.pin_feed=pin_all_feeds
module.prepare(root,config)
assert module.config_values((root/'.config').read_text())==module.config_values(config.read_text()), 'Resolved full config differs from installed build'
resolved=json.loads((root/'.fxs-build-source.json').read_text())
for name,details in record['feeds'].items():
    assert resolved['feeds'][name]['commit']==details['commit'], f'Feed mismatch: {name}'
print('Exact baseline config and feed commits reproduced; instrumentation is separate.')
