#!/bin/bash
# Link in MY overlay, as the kernel session's k03-link.sh "new" (its display and drivers archives, our three pinned archives),
# with or without my kern_exec.o:
#   control BASE   no object of mine              -> must be byte for byte the kernel session's kernel of that base
#   new     BASE   + $M/core-new/bsd/DEVELOPMENT/kern_exec.o (0080 + 0081)
# BASE: kit   = the kit candidate 2cc01be7 (xnu.macho 579fcf74...): XNU-proper objects are the build's
#       core  = + the kernel session's core-new objects (its hosted 0077-0079; xnu.macho read from its link-new at run time)
#   ns.sh c03-link.sh control|new kit|core
set -euo pipefail
WHAT=${1:?control|new}; BASE=${2:?kit|core}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
OUT=$M/link-$WHAT-$BASE
DISPA=$KS/display-built/libNativeLegacyDisplay.late.a; DRVA=$KS/drivers-new/liboneiosdrivers.a
NETA=$NOPC/wifi-ts/patched.a; HIDA=$NOPC/btn/hid-new/liboneioshid.a; STOA=$NOPC/discard/storage-built/liboneioshostedstorage.a
for f in "$NETA" "$HIDA" "$STOA" "$DISPA" "$DRVA"; do [ -f "$f" ] || { echo "missing $f"; exit 2; }; done
[ "$(sha256sum "$DISPA" | cut -c1-8)" = f13f67fd ] && [ "$(sha256sum "$DRVA" | cut -c1-8)" = 1af32971 ] || { echo "the kernel session's display/drivers archives are not the kit candidate's any more"; sha256sum "$DISPA" "$DRVA"; exit 3; }
echo "net $(sha256sum "$NETA" | cut -c1-8) hid $(sha256sum "$HIDA" | cut -c1-8) storage $(sha256sum "$STOA" | cut -c1-8) display $(sha256sum "$DISPA" | cut -c1-8) drivers $(sha256sum "$DRVA" | cut -c1-8)"
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
cp "$NETA" "$W/tree/build/oneios-net/liboneiosnet.a"
cp "$HIDA" "$W/tree/build/oneios-hid/liboneioshid.a"
cp "$STOA" "$W/tree/build/oneios-hosted-storage/liboneioshostedstorage.a"
cp "$DISPA" "$D/libNativeLegacyDisplay.late.a"
cp "$DRVA" "$W/tree/build/oneios-drivers/liboneiosdrivers.a"
LOWO=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
for o in osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo iokit/DEVELOPMENT/IOUserClient.cpo bsd/DEVELOPMENT/kern_exec.o; do
	src=$LOWO/$o
	if [ "$BASE" = core ] && [ -f "$KS/core-new/$o" ]; then src=$KS/core-new/$o; fi
	if [ "$WHAT" = new ] && [ "$o" = bsd/DEVELOPMENT/kern_exec.o ]; then src=$M/core-new/$o; fi
	cp -p "$src" "$O/$o"          # -p: the linker records each object's modification time
	echo "core $o $(sha256sum "$O/$o" | cut -c1-16) from $src" >> "$OUT/inputs.txt"
done
cat "$OUT/inputs.txt" | sed "s#$LOWO#(the build's)#; s#$KS#(kernel session)#; s#$M#(mine)#"
export LINKARCHIVES_FILE=$NOPC/work/stub1/linkarchives
export OUTPATH=$O/stub/mach.development.bcm2837.unstripped.noctf
export NOCMP=1
bash "$HERE/relink-dev.sh" 2>&1 | grep -v "^+ " | cut -c1-200 | tail -4
cp "$OUTPATH" "$OUT/unstripped"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
cp "$OUT/unstripped" "$OUT/xnu.macho"
/root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
sha256sum "$OUT/xnu.macho"; ls -la "$OUT/xnu.macho"
if [ "$WHAT" = control ]; then
	case $BASE in kit) want=579fcf7452128cc7c48bc0a7d88523578e38d3c9e006fd49ed359c75c6a9b41d ;; core) want=$(sha256sum "$KS/link-new/xnu.macho" | cut -c1-64) ;; esac
	if [ "$(sha256sum "$OUT/xnu.macho" | cut -c1-64)" = "$want" ]; then echo "CONTROL OK ($BASE): byte for byte the kernel session's kernel ${want:0:8}..."
	else echo "CONTROL FAILED ($BASE): wanted ${want:0:8}..."; exit 1; fi
fi
