set -euo pipefail
K=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
LOWT=/root/asoft-kernel-nopc/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
P=$K/port6; rm -rf $P; mkdir -p $P; cp -r $K/port5/a $K/port5/b $K/port5/files.txt $P/
for f in bsd/kern/kern_exit.c; do mkdir -p $P/a/$(dirname $f) $P/b/$(dirname $f); cp $LOWT/.cache/xnu-work/$f $P/a/$f; cp $LOWT/.cache/xnu-work/$f $P/b/$f; echo $f >> $P/files.txt; done
sort -u -o $P/files.txt $P/files.txt
cp -r $P/b $P/b5      # = kit b37b6578's tree (+ untouched kern_exit.c), for the 0086 diff
grep -n "^proc_exit(" $P/b/bsd/kern/kern_exit.c
grep -c "XNU_HOSTED\|asoft\|oneios" $P/b/bsd/kern/kern_exit.c || true
du -sh $P
