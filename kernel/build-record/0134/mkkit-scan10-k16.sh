#!/bin/bash
# The watch kernel kit with k16 + 0134: the files of kits-020's hostedwatch-kernel-kit-24S118-nanosettings.tar.gz (the 0.2.0 pin, k16),
# kernel/xnu.macho replaced; a tar as 0133/mkkit16.sh makes it (sorted, owner 0, fixed mtime, gnu, gzip -9 -n). Also repacks the
# unchanged kit as a control (must give the pinned kit's bytes).
set -euo pipefail
K=/mnt/c/asoft-runs/guests-020/kits-020
SRC=$K/hostedwatch-kernel-kit-24S118-nanosettings.tar.gz
XNU=${XNU:-/root/asoft-watch/k16s10/link-k16s10/xnu.macho}
OUT=${OUT:-/mnt/c/asoft-runs/scan10/hostedwatch-kernel-kit-24S118-scan10-k16.tar.gz}
W=/root/asoft-watch/kit16s10; rm -rf $W; mkdir -p $W/x $W/ctl
tar -xzf $SRC -C $W/x
tar -xzf $SRC -C $W/ctl
(cd $W/x && find . -type f | sed 's|^\./||' | LC_ALL=C sort > ../list)
TARF="--sort=name --owner=0 --group=0 --numeric-owner --mtime=2026-12-17T00:00:00Z --format=gnu"
tar $TARF -cf $W/ctl.tar -C $W/ctl -T $W/list; gzip -9 -n -k $W/ctl.tar
echo "control repack $(sha256sum $W/ctl.tar.gz | cut -c1-64)  pinned $(sha256sum $SRC | cut -c1-64)"
cat $XNU > $W/x/kernel/xnu.macho
tar $TARF -cf $W/kit.tar -C $W/x -T $W/list; gzip -9 -n -k $W/kit.tar
cp $W/kit.tar.gz $OUT
ls -l $OUT; sha256sum $OUT
