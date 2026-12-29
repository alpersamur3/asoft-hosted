#!/bin/bash
# XNU-proper objects from their own compile records (build/xnu/ios-obj/<CONFIG>/**/NAME.o.json), in my overlay.
#   control   the build's sources as they are            -> each object must be byte for byte the build's
#   new       hosted 0077, 0078, 0079, 0080 of MY tree applied -> the four objects of the new kit
#   ns.sh k07-core.sh control|new
set -euo pipefail
WHAT=${1:?control|new}
. "$(dirname "$0")/env.inc"
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
LOWT=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
SRCS="osfmk/vm/vm_map.c osfmk/arm64/hosted/hosted_user.c bsd/kern/kern_sysctl.c iokit/Kernel/IOPMrootDomain.cpp"
OBJS="osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo"
OUT=$M/core-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT"
for s in $SRCS; do cp "$LOWT/.cache/xnu-work/$s" "$X/$s"; done          # the build's sources, whatever an earlier run left
if [ "$WHAT" = new ]; then
	for p in 0077 0078 0079 0080; do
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
	echo "CONTROL OK: the four objects are byte for byte the build's"
fi
