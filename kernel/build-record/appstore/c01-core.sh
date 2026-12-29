#!/bin/bash
# bsd/kern/kern_exec.c from its own compile record, in my overlay.
#   control   the build's source as it is                  -> the object must be byte for byte the build's
#   new       my patches (D:\...\appstore\kernel\patches)  -> $M/core-new/bsd/DEVELOPMENT/kern_exec.o
#   ns.sh c01-core.sh control|new
set -euo pipefail
WHAT=${1:?control|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
s=bsd/kern/kern_exec.c; o=bsd/DEVELOPMENT/kern_exec.o
OUT=$M/core-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT/$(dirname $o)"
cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; rm -f "$X/bsd/kern/oneios_service_addon.inc"          # the build's source; a file an earlier "new" run made
if [ "$WHAT" = new ]; then
	for f in "$HERE"/patches/*.patch; do
		echo "== $(basename "$f")"; grep -v '^#' "$f" | patch -p1 -d "$X" --no-backup-if-mismatch
	done
	cp "$X/$s" "$OUT/kern_exec.c"
fi
python3 -I - "$O/$o.json" "$O/$o" <<'PY'
import json, sys, os, subprocess
rec = json.loads(open(sys.argv[1]).read().strip().rstrip(','))
obj = sys.argv[2]
assert os.path.join(rec['directory'], rec['output']) == obj, (rec['directory'], rec['output'])
if os.path.exists(obj): os.unlink(obj)
p = subprocess.run(rec['arguments'], cwd=rec['directory'], capture_output=True, text=True)
if p.stderr.strip(): print(p.stderr[-6000:])
if p.returncode: sys.exit('compile failed: ' + rec['file'])
PY
cp -p "$O/$o" "$OUT/$o"
if cmp -s "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o" "$O/$o"; then echo "same     $o"; else echo "CHANGED  $o  $(sha256sum "$O/$o" | cut -c1-64)"; fi
if [ "$WHAT" = control ]; then
	cmp -s "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o" "$O/$o" || { echo "CONTROL FAILED: $o"; exit 1; }
	echo "CONTROL OK: kern_exec.o is byte for byte the build's"
fi
