#!/bin/bash
# The watch kernel kit with k15: the files of kits-020's hostedwatch-kernel-kit-24S118.tar.gz, kernel/xnu.macho replaced, watch/xnuhost.conf
# with mouse=1; a tar as C:\Users\me\t1216\kits020\make.sh makes it (sorted, owner 0, fixed mtime, gnu, gzip -9 -n).
HERE=/root/wt/scan10-watch-kernel/kernel/build-record/0132
set -euo pipefail
K=/mnt/c/asoft-runs/guests-020/kits-020
SRC=$K/hostedwatch-kernel-kit-24S118.tar.gz
XNU=${XNU:-/root/asoft-watch/k15/link-k15/xnu.macho}
OUT=${OUT:-$K/hostedwatch-kernel-kit-24S118-crown.tar.gz}
W=/root/asoft-watch/kit15s10; rm -rf $W; mkdir -p $W/x $W/ctl
tar -xzf $SRC -C $W/x
(cd $W/x && find . -type f | sed 's|^\./||' | LC_ALL=C sort > ../list)
# the recipe on the unchanged kit: must give the kit's own bytes (as far as the recipe is the same one)
tar -xzf $SRC -C $W/ctl
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-17 00:00:00 UTC' --format=gnu -cf $W/ctl.tar -C $W/ctl -T $W/list
gzip -9 -n -k $W/ctl.tar
echo "control (the original kit's files, the recipe): $(sha256sum $W/ctl.tar.gz | cut -c1-16)  original: $(sha256sum $SRC | cut -c1-16)"
# the new kit
cat $XNU > $W/x/kernel/xnu.macho
python3 -I $HERE/conf-edit.py $W/x/watch/xnuhost.conf
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-17 00:00:00 UTC' --format=gnu -cf $W/kit.tar -C $W/x -T $W/list
gzip -9 -n -k $W/kit.tar
cp $W/kit.tar.gz $OUT
(cd $W/x && sha256sum $(cat ../list) > ../kit.sums.files)
ls -l $OUT; sha256sum $OUT
