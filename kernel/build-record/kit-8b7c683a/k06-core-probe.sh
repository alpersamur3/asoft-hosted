#!/bin/bash
# Probe only (nothing of it enters the kit): can ONE object of the XNU core be rebuilt byte for byte from its compile
# record? iokit IOUserClient.cpo is the object hosted patch 0069 would change.       ns.sh k06-core-probe.sh
set -euo pipefail
. "$(dirname "$0")/env.inc"
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
R=$O/iokit/DEVELOPMENT/IOUserClient.cpo.json
ls -la "$R" "$O/iokit/DEVELOPMENT/IOUserClient.cpo" 2>&1 | cut -c1-200
python3 -I - "$R" "$M/core-probe" <<'PY'
import json, sys, os, subprocess, hashlib, shlex
rec = json.loads(open(sys.argv[1]).read().strip().rstrip(',')); out = sys.argv[2]; os.makedirs(out, exist_ok=True)
print('record keys:', sorted(rec.keys()) if isinstance(rec, dict) else type(rec))
r = rec[0] if isinstance(rec, list) else rec
cmd = r.get('arguments') or shlex.split(r['command'])
src = r.get('file'); cwd = r.get('directory'); obj = r.get('output')
print('file', src, 'dir', cwd, 'output', obj, 'argc', len(cmd))
print('source exists:', os.path.exists(src if os.path.isabs(src) else os.path.join(cwd, src)))
orig = obj if os.path.isabs(obj) else os.path.join(cwd, obj)
h0 = hashlib.sha256(open(orig, 'rb').read()).hexdigest()
os.rename(orig, orig + '.build')          # in my overlay's upper only
try:
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    print('rc', p.returncode, p.stderr[-600:])
    h1 = hashlib.sha256(open(orig, 'rb').read()).hexdigest() if os.path.exists(orig) else None
finally:
    if os.path.exists(orig): os.replace(orig, os.path.join(out, 'IOUserClient.cpo.rebuilt'))
    os.rename(orig + '.build', orig)
print('build ', h0); print('rebuilt', h1); print('IDENTICAL' if h0 == h1 else 'DIFFERENT')
PY
