#!/bin/bash
# The iOS 16 kernel kit with a new kernel: the files of the 0.2.0 pin (kits-020's hosted16-kernel-kit-20H392.tar.gz), kernel/xnu.macho replaced; a tar as kits020/make.sh makes it
# (sorted, owner 0, fixed mtime, gnu, gzip -9 -n). The recipe on the unchanged kit is run first and compared with the kit's own bytes.
set -euo pipefail
SRC=/mnt/c/asoft-runs/guests-020/kits-020/hosted16-kernel-kit-20H392.tar.gz
XNU=${XNU:?xnu.macho}
OUT=${OUT:?out kit}
W=/root/asoft-watch/kit16s10-make; rm -rf $W; mkdir -p $W/x $W/ctl
tar -xzf $SRC -C $W/x
(cd $W/x && find . -type f | sed 's|^\./||' | LC_ALL=C sort > ../list)
tar -xzf $SRC -C $W/ctl
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-17 00:00:00 UTC' --format=gnu -cf $W/ctl.tar -C $W/ctl -T $W/list
gzip -9 -n -k $W/ctl.tar
echo "control (the original kit's files, the recipe): $(sha256sum $W/ctl.tar.gz | cut -c1-16)  original: $(sha256sum $SRC | cut -c1-16)"
cat $XNU > $W/x/kernel/xnu.macho
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-17 00:00:00 UTC' --format=gnu -cf $W/kit.tar -C $W/x -T $W/list
gzip -9 -n -k $W/kit.tar
cp $W/kit.tar.gz $OUT
ls -l $OUT; sha256sum $OUT
