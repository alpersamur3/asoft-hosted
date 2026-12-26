#!/bin/bash
# The watch kernel kit with k16: the files of kits-020's hostedwatch-kernel-kit-24S118-crown.tar.gz (k15's kit; xnuhost.conf already has
# mouse=1), kernel/xnu.macho replaced; a tar as mkkit15.sh makes it (sorted, owner 0, fixed mtime, gnu, gzip -9 -n).
set -euo pipefail
K=/mnt/c/asoft-runs/guests-020/kits-020
SRC=$K/hostedwatch-kernel-kit-24S118-crown.tar.gz
XNU=${XNU:-/root/asoft-watch/k16/link-k16/xnu.macho}
OUT=${OUT:-$K/hostedwatch-kernel-kit-24S118-nanosettings.tar.gz}
W=/root/asoft-watch/kit16; rm -rf $W; mkdir -p $W/x
tar -xzf $SRC -C $W/x
(cd $W/x && find . -type f | sed 's|^\./||' | LC_ALL=C sort > ../list)
cat $XNU > $W/x/kernel/xnu.macho
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-17 00:00:00 UTC' --format=gnu -cf $W/kit.tar -C $W/x -T $W/list
gzip -9 -n -k $W/kit.tar
cp $W/kit.tar.gz $OUT
ls -l $OUT; sha256sum $OUT
