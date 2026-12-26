#!/bin/bash
# Compile the three objects of 0130 from their own compile records, in my overlay (as appstore f62-core.sh).
#   a   the release tree's sources (0089 + 0091; src/a): control, each object must equal core9-b's / the build's
#   b   + 0130 (src/b) -> $M/core-b
#   ns.sh core.sh a|b
set -euo pipefail
WHAT=${1:?a|b}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
P=$M/src
OUT=$M/core-$WHAT; rm -rf "$OUT"; mkdir -p "$OUT"
FILES="bsd/kern/kern_exec.c iokit/bsddev/IOKitBSDInit.cpp bsd/kern/oneios_hosted_root.c"
EXTRA="bsd/kern/oneios_service_addon.inc"
for s in $FILES $EXTRA; do cp "$P/$WHAT/$s" "$X/$s"; done
python3 -I - "$O" "$OUT" $FILES <<'PY'
import json, sys, os, subprocess, glob, shutil, hashlib
O, OUT, srcs = sys.argv[1], sys.argv[2], sys.argv[3:]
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
    if p.returncode or p.stderr.strip(): print(p.stderr[-6000:])
    if p.returncode: sys.exit('compile failed: ' + s)
    rel = os.path.relpath(obj, O)
    os.makedirs(os.path.dirname(os.path.join(OUT, rel)), exist_ok=True)
    shutil.copy2(obj, os.path.join(OUT, rel))
    print('obj %-42s %s' % (rel, hashlib.sha256(open(obj, 'rb').read()).hexdigest()[:16]))
PY
for s in $FILES; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done; rm -f "$X/bsd/kern/oneios_service_addon.inc"
# controls
LOWO=$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
for f in $(cd $OUT && find . -type f | sed 's#^\./##' | sort); do
	ref=$LOWO/$f; [ -f $A9/core9-b/$f ] && ref=$A9/core9-b/$f
	cmp -s $OUT/$f $ref && echo "SAME as ${ref%%/$f}: $f" || echo "DIFFERS from ${ref%%/$f}: $f"
done
