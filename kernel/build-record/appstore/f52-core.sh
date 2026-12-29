#!/bin/bash
# Compile every object whose source port4 holds, from its own compile record, in my overlay.
#   b7  kit 31b4d474 tree -> control: every object = core7-b (others = core6-b)
#   b   + 0088 -> $M/core8-b
#   ns.sh f02-core.sh u|b
set -euo pipefail
WHAT=${1:?b7|b}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
P=$HERE/port8
OUT=$M/core8-$WHAT; rm -rf "$OUT"; mkdir -p "$OUT"
FILES=$(cat $P/files.txt)
for s in $FILES; do cmp -s "$LOWT/.cache/xnu-work/$s" "$P/a/$s" || { echo "port8/a/$s is not the build's"; exit 3; }; done
CHANGED=$(for s in $FILES; do cmp -s "$P/a/$s" "$P/$WHAT/$s" || echo $s; done)
for s in $CHANGED; do cp "$P/$WHAT/$s" "$X/$s"; done
rm -f "$X/bsd/kern/oneios_service_addon.inc"; cp "$P/$WHAT/bsd/kern/oneios_service_addon.inc" "$X/bsd/kern/"
python3 -I - "$O" "$OUT" "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837" $CHANGED <<'PY'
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
    print('obj %-42s %s' % (rel, hashlib.sha256(open(obj, 'rb').read()).hexdigest()[:16]))
PY
for s in $CHANGED; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done; rm -f "$X/bsd/kern/oneios_service_addon.inc"
# controls
C4=$M/core7-b
for f in $(cd $OUT && find . -type f | sed 's#^\./##' | sort); do
	if [ -f $C4/$f ]; then cmp -s $OUT/$f $C4/$f && echo "SAME as core7-b: $f" || echo "DIFFERS from core7-b: $f"; else cmp -s $OUT/$f $LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$f && echo "SAME as the build's: $f" || echo "CHANGED (no core7-b object): $f"; fi
done
