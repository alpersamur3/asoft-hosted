#!/bin/bash
# Attempt 3 (on kit 8b7c683a): the four XNU objects my patches touch, from their own compile records, in my overlay.
#   control   port3/a  (the build's sources)          -> each object byte for byte the build's
#   new       port3/b2 (0081 + 0082 + 0083 applied)   -> $M/core3-new/...
#   ns.sh e01-core.sh control|new
set -euo pipefail
WHAT=${1:?control|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
case $WHAT in control) SRC=$HERE/port3/a ;; new) SRC=$HERE/port3/b2 ;; *) exit 2 ;; esac
SRCS="bsd/kern/kern_exec.c security/mac_base.c bsd/kern/kern_descrip.c bsd/kern/kern_mman.c"
OBJS="bsd/DEVELOPMENT/kern_exec.o security/DEVELOPMENT/mac_base.o bsd/DEVELOPMENT/kern_descrip.o bsd/DEVELOPMENT/kern_mman.o"
OUT=$M/core3-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT"
for s in $SRCS; do cmp -s "$LOWT/.cache/xnu-work/$s" "$HERE/port3/a/$s" || { echo "port3/a/$s is not the build's source"; exit 3; }; cp "$SRC/$s" "$X/$s"; done
rm -f "$X/bsd/kern/oneios_service_addon.inc"; [ -f "$SRC/bsd/kern/oneios_service_addon.inc" ] && cp "$SRC/bsd/kern/oneios_service_addon.inc" "$X/bsd/kern/"
for o in $OBJS; do
	python3 -I - "$O/$o.json" "$O/$o" <<'PY'
import json, sys, os, subprocess
rec = json.loads(open(sys.argv[1]).read().strip().rstrip(','))
obj = sys.argv[2]
assert os.path.join(rec['directory'], rec['output']) == obj, (rec['directory'], rec['output'])
if os.path.exists(obj): os.unlink(obj)
p = subprocess.run(rec['arguments'], cwd=rec['directory'], capture_output=True, text=True)
if p.returncode or p.stderr.strip(): print(p.stderr[-6000:])
if p.returncode: sys.exit('compile failed: ' + rec['file'])
PY
	mkdir -p "$OUT/$(dirname "$o")"; cp -p "$O/$o" "$OUT/$o"
	if cmp -s "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o" "$O/$o"; then echo "same     $o"; else echo "CHANGED  $o  $(sha256sum "$O/$o" | cut -c1-16)"; fi
done
if [ "$WHAT" = control ]; then
	for o in $OBJS; do cmp -s "$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o" "$O/$o" || { echo "CONTROL FAILED: $o"; exit 1; }; done
	echo "CONTROL OK: the four objects are byte for byte the build's"
fi
