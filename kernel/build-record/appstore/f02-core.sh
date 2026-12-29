#!/bin/bash
# Compile every object whose source port4 holds, from its own compile record, in my overlay.
#   u   unrenamed tree -> control: each object must equal the r3 / kit 8b7c683a / build's object
#   b   renamed tree + 0084 -> $M/core4-new; the build-tree ones are compared with the rooted line's renamed obj-new
#   ns.sh f02-core.sh u|b
set -euo pipefail
WHAT=${1:?u|b}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
P=$HERE/port4
OUT=$M/core4-$WHAT; rm -rf "$OUT"; mkdir -p "$OUT"
FILES=$(cat $P/files.txt)
for s in $FILES; do cmp -s "$LOWT/.cache/xnu-work/$s" "$P/a/$s" || { echo "port4/a/$s is not the build's"; exit 3; }; done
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
K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a/objects; R3=$M/core3-new; RN=/root/oneios-sms-kernel/obj-new
for f in $(cd $OUT && find . -type f | sed 's#^\./##' | sort); do
	case $WHAT in
		u) ref=""; for d in $R3 $K6; do [ -f $d/$f ] && ref=$d/$f; done ;;
		b) ref=""; [ -f $RN/$f ] && [ $f != bsd/DEVELOPMENT/kern_exec.o ] && ref=$RN/$f ;;
	esac
	if [ -n "$ref" ]; then cmp -s $OUT/$f $ref && echo "SAME as $(dirname $(dirname $(dirname $ref)) | sed 's#.*/##'): $f" || echo "DIFFERS from $ref: $f"; else echo "no reference: $f"; fi
done
