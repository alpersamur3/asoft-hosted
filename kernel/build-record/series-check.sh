#!/bin/bash
# One patch series for kit 5a1b537e's XNU sources, checked by applying it.
#   a   = the PC build's sources of every changed file (hosted 0001-0076, old names)
#   r0  = a with rename-ours.py (the names c3aa041's 0070-0076 have)
# 0077-0080 are remade in the final names (kit 8b7c683a's patches + rename); 0081-0089 and 0091 are applied as they are.
# The end must equal the sources kit 5a1b537e's objects were compiled from (appstore port9 + 0089, x18 b).
set -euo pipefail
K=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a/hosted-patches
REN=/mnt/d/asoft-android/tmp-rooted-d2/sms-kernel/rename-ours.py
AP=/root/oneios-sync-1206/wt-appstore/tools/sapd/asoft/kernel
X18=/root/asoft-x18
LOWT=/root/asoft-kernel-nopc/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/.cache/xnu-work
S=/root/asoft-hosted-stage/series; rm -rf $S; mkdir -p $S/out
FILES="$(cat $K/port9/files.txt) osfmk/arm64/machine_routines.c osfmk/arm64/pcb.c"
mkdir -p $S/a
for f in $FILES; do mkdir -p $S/a/$(dirname $f); cp $LOWT/$f $S/a/$f; done
ren() { for f in $FILES; do python3 -I $REN source $1/$f > /dev/null; done;
	# the compiled source kept this one comment line of 0078 as it was (today's rename-ours.py would change it)
	sed -i 's/ASoftware hosted (0082): the shared cache/OneiOS hosted (0082): the shared cache/' $1/bsd/kern/kern_sysctl.c; }
cp -r $S/a $S/old; cp -r $S/a $S/cur; ren $S/cur            # old = old names (to apply k6's patches), cur = final names
for p in 0077-madvise-reusable-skip 0078-dyld-rw-data-const 0079-root-domain-grant 0080-process-gone-interrupts; do
	cp -r $S/cur $S/prev
	grep -v '^#' $K6/$p.patch | patch -p1 -d $S/old --no-backup-if-mismatch -s
	rm -rf $S/cur; cp -r $S/old $S/cur; ren $S/cur
	{ grep '^#' $K6/$p.patch | python3 -I $REN source /dev/stdin 2>/dev/null || grep '^#' $K6/$p.patch; } > $S/out/$p.patch.hdr || true
	( cd $S && diff -urN prev cur | sed -e 's#^--- prev/#--- a/#' -e 's#^+++ cur/#+++ b/#' -e '/^diff -urN/d' -e 's#\t20[0-9-]* [0-9:.]* [+-][0-9]*$##' ) > $S/out/$p.patch.body || true
	rm -rf $S/prev
	echo "remade $p: $(grep -c '^@@' $S/out/$p.patch.body) hunks"
done
for p in $AP/0081-*.patch $AP/0082-*.patch $AP/0083-*.patch $AP/0084-*.patch $AP/0085-*.patch $AP/0086-*.patch $AP/0087-*.patch $AP/0088-*.patch $AP/0089-*.patch $X18/0091-*.patch; do
	if grep -v '^#' $p | patch -p1 -d $S/cur --no-backup-if-mismatch -s > $S/out/apply.log 2>&1; then echo "applies $(basename $p)"; else echo "FAILS  $(basename $p)"; head -5 $S/out/apply.log; exit 4; fi
done
# the end against what was compiled
bad=0
for f in $FILES; do
	want=$K/port9/b/$f
	case $f in osfmk/arm64/machine_routines.c|osfmk/arm64/pcb.c) want=$X18/b/$f ;; esac
	cmp -s $S/cur/$f $want || { echo "DIFFERS $f"; bad=$((bad + 1)); }
done
echo "files $(echo $FILES | wc -w), differing from the compiled sources: $bad"
