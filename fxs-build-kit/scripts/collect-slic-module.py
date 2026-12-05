#!/usr/bin/env python3
"""Export a diagnostic-only module, requiring the installed kernel package ABI."""
import argparse, hashlib, json, pathlib, shutil, subprocess
p=argparse.ArgumentParser();p.add_argument('--openwrt',type=pathlib.Path,required=True);p.add_argument('--evidence',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
root=a.openwrt.resolve(); evidence=a.evidence.resolve(); out=a.output.resolve()
report=json.loads((evidence/'fxs-build-verification.json').read_text())
expected='6.18.64~dbe3739a30f9016bd60804e1647ca0e1-r1'
assert report['static_artifact_checks']=='passed'
assert report['kernel_package_version']==expected, 'Refusing foreign kernel ABI'
assert hashlib.sha256((evidence/'final.config').read_bytes()).hexdigest()=='1f68289adf63c80ce2fb263d53eef2316ad628270ece683e5f6b36e63fd41ec3'
modules=list(root.glob('build_dir/target-*/linux-rtl9617c_generic/rtl9617c-fxs-1.1.0/kmod/rtl9617c-fxs.ko'))
assert len(modules)==1, f'Expected one diagnostic module: {modules}'
module=modules[0]; data=module.read_bytes()
assert data[:6]==b'\x7fELF\x02\x01' and int.from_bytes(data[18:20],'little')==183, 'Not little-endian ARM64 ELF'
assert b'diagnostic_only' in data and b'SLIC_DIAG' in data, 'Missing diagnostic instrumentation'
assert b'vermagic=6.18.64 SMP mod_unload aarch64' in data, 'Unexpected vermagic'
assert not out.exists(), 'Refuse to overwrite diagnostic output'
out.mkdir(); shutil.copy2(module,out/'rtl9617c-fxs.ko')
for name in ['fxs-build-verification.json','final.config','source.json']:
    shutil.copy2(evidence/name,out/name)
shutil.copytree(evidence/'slic-instrumentation',out/'slic-instrumentation')
metadata={'schema':1,'kernel_package_version':expected,'installed_firmware_run':47475301678,'hardware_validation':'not performed','load_parameter_required':'diagnostic_only=1','module_sha256':hashlib.sha256(data).hexdigest(),'scope':'electrical parameters, MMIO write values and explicit delays unchanged; logging adds overhead and transport errors propagate strictly; diagnostic_only stops before analog initialization'}
(out/'diagnostic-module.json').write_text(json.dumps(metadata,indent=2)+'\n')
files={p.relative_to(out).as_posix():hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(out.rglob('*')) if p.is_file()}
(out/'sha256.json').write_text(json.dumps(files,indent=2)+'\n')
print(json.dumps(metadata,indent=2))
