#!/bin/bash
# XNU objects whose sources carry our names (hosted 0070-0074 are in the build's patched tree .cache/xnu-work; 0079 and
# 0082 are applied here; 0075/0076 were never in a kit and stay out), each recompiled from its own compile record in my
# overlay of the PC build tree.
#   ctl   the unrenamed patches (src-a)                         -> each object = the kit's (build's, 8e7a90dc's or 0082's)
#   new   the renamed patches (src) + rename-ours.py source     -> the renamed kit's objects
#   ns.sh k08-core.sh ctl|new
set -euo pipefail
WHAT=${1:?ctl|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
case $WHAT in ctl) SRC=$M/src-a ;; new) SRC=$M/src ;; *) exit 2 ;; esac
P=$SRC/kernel/patches/oneios-hosted
OUT=$M/obj-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT"
# every file 0070-0074 touch, plus IOPMrootDomain.cpp (0079) and kern_exec.c (0082)
FILES=$(for p in 0070 0071 0072 0073 0074 0079 0082; do grep -h '^+++ b/' "$P/$p"-*.patch | cut -c7- | awk '{print $1}'; done | sort -u)
for s in $FILES; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done
for p in 0079 0082; do
	f=$(ls "$P/$p"-*.patch); echo "== apply $(basename "$f")"; grep -v '^#' "$f" | patch -p1 -d "$X" --no-backup-if-mismatch | sed 's/^/   /'
done
NEED=""
for s in $FILES; do
	n=$(python3 -I "$HERE/rename-ours.py" source --check "$X/$s" | awk '{print $1}')
	case $s in iokit/Kernel/IOPMrootDomain.cpp|bsd/kern/kern_exec.c) NEED="$NEED $s" ;; *) [ "$n" = 0 ] || NEED="$NEED $s" ;; esac
	[ "$WHAT" = new ] && python3 -I "$HERE/rename-ours.py" source "$X/$s" > /dev/null
	left=$(python3 -I "$HERE/rename-ours.py" source --check "$X/$s" | awk '{print $1}')
	echo "src $s: our old names $n, left after this step $left"
done
echo "== recompiled:$NEED"
python3 -I - "$O" "$OUT" "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837" $NEED <<'PY'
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
    if p.returncode or p.stderr.strip(): print(p.stderr[-2000:])
    if p.returncode: sys.exit('compile failed: ' + s)
    rel = os.path.relpath(obj, O)
    os.makedirs(os.path.dirname(os.path.join(OUT, rel)), exist_ok=True)
    shutil.copy2(obj, os.path.join(OUT, rel))
    h = hashlib.sha256(open(obj, 'rb').read()).hexdigest()
    print('obj %-40s %s  (build\'s %s)' % (rel, h[:16], hashlib.sha256(open(os.path.join(LOWO, rel), 'rb').read()).hexdigest()[:16]))
PY
# the overlay's sources go back to the build's
for s in $FILES; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done
