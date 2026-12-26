#!/bin/bash
# The iOS 16 kernel (k11-fix: asoft/ios16-fix-kernel 25cd947) linked as link15.sh links the watch's: the same relink, the objects of /root/asoft-ios16m/k11-fix/link-fix/inputs.txt
# (the 12 appstore-line objects now from /root/asoft-watch/core15, each checked against the hash that record has), the archives of gen15-ctl (their hashes equal the record's),
# and the display archive given in DISP (the record's libNativeLegacyDisplay f06b9c89 for the control).
#   ns15.sh link-ios16.sh NAME HIDGEN OUTROOT        env DISP=...
set -euo pipefail
HERE=/root/wt/scan10-watch-kernel/kernel/build-record/0132
OBJLIST=/mnt/c/Users/me/t1216/scan10/ios16-objs.txt
WHAT=${1:?name}
OUTROOT=${3:-/root/asoft-watch/k16}
DISP=${DISP:?display archive}
SC=/root/asoft-watch/scripts
. $SC/env.inc
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
B=$W/tree/build
GEN=/root/asoft-watch/gen15-ctl
OUT=$OUTROOT/link-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
put() { [ -f "$1" ] || { echo "missing $1"; exit 2; }; cp "$1" "$2"; echo "arch $(basename "$2") $(sha256sum "$2" | cut -c1-16)" | tee -a "$OUT/inputs.txt"; }
put $GEN/oneios-net/liboneiosnet.a "$B/oneios-net/liboneiosnet.a"
put $GEN/oneios-hid/liboneioshid.a "$B/oneios-hid/liboneioshid.a"
put $GEN/oneios-hosted-storage/liboneioshostedstorage.a "$B/oneios-hosted-storage/liboneioshostedstorage.a"
put $GEN/oneios-baseband/liboneiosbaseband.a "$B/oneios-baseband/liboneiosbaseband.a"
put $GEN/oneios-audio/liboneiosaudio.a "$B/oneios-audio/liboneiosaudio.a"
put $DISP "$B/native-legacy-display/libNativeLegacyDisplay.late.a"
put $GEN/oneios-drivers/liboneiosdrivers.a "$B/oneios-drivers/liboneiosdrivers.a"
while read -r rel want src; do
	[ -f "$src" ] || { echo "missing $src"; exit 2; }
	got=$(sha256sum "$src" | cut -c1-16)
	[ "$got" = "$want" ] || { echo "DIFFERS $rel got $got want $want"; exit 3; }
	cp -p "$src" "$O/$rel"
	echo "obj $rel $got $src" >> "$OUT/inputs.txt"
done < $OBJLIST
cp -p /root/asoft-ios16m/new/osfmk/DEVELOPMENT/hosted_task_ios16_server.o "$O/osfmk/DEVELOPMENT/"
cp "$O/link.filelist" "$O/link.filelist.i16"; echo "$O/osfmk/DEVELOPMENT/hosted_task_ios16_server.o" >> "$O/link.filelist.i16"
# a linked kernel records each object's mtime (N_OSO): the pinned k11-fix's, read from its xnu.macho, put back on the objects this link copies
while read -r mtime rel; do if grep -q "^$rel " $OBJLIST || [ "$rel" = osfmk/DEVELOPMENT/hosted_task_ios16_server.o ]; then touch -d "@$mtime" "$O/$rel"; fi; done < /mnt/c/Users/me/t1216/scan10/ios16-mtimes.txt
STUB=$OUT/stub; mkdir -p $STUB
cp /root/asoft-macos-setup/res-cmb14kit/stub/corecrypto_stub.c $STUB/corecrypto_stub.c
CLANG=$T/unixnu/CommandLineTools/usr/bin/clang
$CLANG -arch arm64e -mkernel -ffreestanding -fno-builtin -fno-stack-check -std=gnu99 -O2 -DKERNEL=1 -c $STUB/corecrypto_stub.c -o $STUB/corecrypto_stub.o
$T/cctools/bin/libtool -static -D -o $STUB/libcorecrypto_kernel_stub.a $STUB/corecrypto_stub.o
echo "stub $(sha256sum $STUB/libcorecrypto_kernel_stub.a | cut -c1-16)" | tee -a "$OUT/inputs.txt"
CCARCH=$W/tree/build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a
sed "s#$CCARCH#$STUB/libcorecrypto_kernel_stub.a#" $O/mach.development.bcm2837.link/mach.development.bcm2837.linkarchives > $OUT/linkarchives
export LINKARCHIVES_FILE=$OUT/linkarchives
export OUTPATH=$O/stub/mach.development.bcm2837.unstripped.noctf
export NOCMP=1
sed -e 's#-filelist link.filelist#-filelist link.filelist.i16#g' -e '/ld-cmd.txt/,/^EOC/d' -e '/^cat > .root.asoft-watch.ld-cmd.txt/d' $SC/relink-dev.sh > $OUT/relink.sh
bash $OUT/relink.sh 2>&1 | grep -v "^+ " | cut -c1-200 | tail -3
cp "$OUTPATH" "$OUT/unstripped"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
cp "$OUT/unstripped" "$OUT/xnu.macho"
/root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
rm -f "$OUT/unstripped"
sha256sum "$OUT/xnu.macho"
