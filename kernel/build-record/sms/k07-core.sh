#!/bin/bash
# kern_exec.o from its own compile record (build/xnu/ios-obj/<CONFIG>/bsd/DEVELOPMENT/kern_exec.o.json), in my overlay
# (copied from the sync-kernel-display session's k07-core.sh; only the object and the patch differ).
#   control   the build's kern_exec.c as it is      -> must be byte for byte the build's kern_exec.o
#   new       hosted 0082 of MY tree applied        -> the kern_exec.o of the new kit
#   ns.sh k07-core.sh control|new
set -euo pipefail
WHAT=${1:?control|new}
. "$(dirname "$0")/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
SRCS="bsd/kern/kern_exec.c"
OBJS="bsd/DEVELOPMENT/kern_exec.o"
OUT=$M/core-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT"
for s in $SRCS; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done
if [ "$WHAT" = new ]; then
	for p in 0082; do
		f=$(ls "$M/src/kernel/patches/oneios-hosted/$p"-*.patch)
		echo "== $(basename "$f")"; grep -v '^#' "$f" | patch -p1 -d "$X" --no-backup-if-mismatch
	done
fi
for o in $OBJS; do
	python3 -I - "$O/$o.json" "$O/$o" <<'PY'
import json, sys, os, subprocess
rec = json.loads(open(sys.argv[1]).read().strip().rstrip(','))
obj = sys.argv[2]
assert os.path.join(rec['directory'], rec['output']) == obj, (rec['directory'], rec['output'])
if os.path.exists(obj): os.unlink(obj)
p = subprocess.run(rec['arguments'], cwd=rec['directory'], capture_output=True, text=True)
if p.returncode or p.stderr.strip(): print(p.stderr[-3000:])
if p.returncode: sys.exit('compile failed: ' + rec['file'])
PY
	mkdir -p "$OUT/$(dirname "$o")"; cp -p "$O/$o" "$OUT/$o"
	if cmp -s "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o" "$O/$o"; then echo "same     $o"; else echo "CHANGED  $o  $(sha256sum "$O/$o" | cut -c1-16)"; fi
done
if [ "$WHAT" = control ]; then
	for o in $OBJS; do cmp -s "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o" "$O/$o" || { echo "CONTROL FAILED: $o"; exit 1; }; done
	echo "CONTROL OK: kern_exec.o is byte for byte the build's"
fi
