#!/bin/bash
# Compile machine_routines.c and pcb.c from their own compile records: a = the build's sources (control: each object must
# equal the build's), b = + 0091. Objects to /root/asoft-x18/core-$1.
#   x18-ns.sh x18-core.sh a|b
set -euo pipefail
WHAT=${1:?a|b}
. /root/oneios-sync-1206/wt-appstore/tools/sapd/asoft/kernel/scripts/env.inc
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
P=/root/asoft-x18
OUT=$P/core-$WHAT; rm -rf "$OUT"; mkdir -p "$OUT"
FILES="osfmk/arm64/machine_routines.c osfmk/arm64/pcb.c"
for s in $FILES; do cmp -s "$LOWT/.cache/xnu-work/$s" "$P/a/$s" || { echo "a/$s is not the build's"; exit 3; }; cp "$P/$WHAT/$s" "$X/$s"; done
python3 -I - "$O" "$OUT" "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837" $FILES <<'PY'
import json, sys, os, subprocess, glob, shutil, hashlib
O, OUT, LOWO, srcs = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
recs = {}
for j in glob.glob(O + '/*/DEVELOPMENT/*.json'):
    r = json.loads(open(j).read().strip().rstrip(','))
    recs.setdefault(r['file'], []).append((j, r))
for s in srcs:
    hits = [(j, r) for f, l in recs.items() if f.endswith('/' + s) for j, r in l]
    assert len(hits) == 1, (s, [h[0] for h in hits])
    j, r = hits[0]
    obj = os.path.join(r['directory'], r['output'])
    assert obj == j[:-5], (obj, j)
    if os.path.exists(obj): os.unlink(obj)
    p = subprocess.run(r['arguments'], cwd=r['directory'], capture_output=True, text=True)
    if p.returncode or p.stderr.strip(): print(p.stderr[-3000:])
    if p.returncode: sys.exit('compile failed: ' + s)
    rel = os.path.relpath(obj, O)
    os.makedirs(os.path.dirname(os.path.join(OUT, rel)), exist_ok=True)
    shutil.copy2(obj, os.path.join(OUT, rel))
    low = os.path.join(LOWO, rel)
    same = hashlib.sha256(open(obj, 'rb').read()).hexdigest() == hashlib.sha256(open(low, 'rb').read()).hexdigest()
    print('obj %-42s %s  %s' % (rel, hashlib.sha256(open(obj, 'rb').read()).hexdigest()[:16], 'SAME as the build' if same else 'differs from the build'))
PY
for s in $FILES; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done
