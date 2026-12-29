#!/bin/bash
# Link the stand-in kernel (as k03-link.sh) with an explicit set of archives and XNU objects, seal, hosted-fixup, seal.
#   ctl8e   kit 8e7a90dc's archives and objects (0001-0074 + 0077-0079)    -> must be its xnu.macho c53396be... byte for byte
#   new     the renamed archives (gen-new) and objects (obj-new; vm_map, hosted_user, kern_sysctl as 8e7a90dc's)
#   ns.sh k09-link.sh ctl8e|new
set -euo pipefail
WHAT=${1:?ctl8e|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
B=$W/tree/build
LOWB=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build
LOWO=$LOWB/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
E8=/root/oneios-sync-kernel-1206/core-new          # 8e7a90dc's four objects, with their modification times
OUT=$M/link-$WHAT
NETA=$NOPC/wifi-ts/patched.a
case $WHAT in
	ctl8e) HIDA=$NOPC/btn/hid-new/liboneioshid.a; STOA=$NOPC/discard/storage-built/liboneioshostedstorage.a
	       BBA=$LOWB/oneios-baseband/liboneiosbaseband.a; AUA=$LOWB/oneios-audio/liboneiosaudio.a
	       DISPA=$M/display-built/libNativeLegacyDisplay.late.a; DRVA=$M/drivers-new/liboneiosdrivers.a ;;
	new)   G=$M/gen-new; HIDA=$G/oneios-hid/liboneioshid.a; STOA=$G/oneios-hosted-storage/liboneioshostedstorage.a
	       BBA=$G/oneios-baseband/liboneiosbaseband.a; AUA=$G/oneios-audio/liboneiosaudio.a
	       DISPA=$G/native-legacy-display/libNativeLegacyDisplay.late.a; DRVA=$G/oneios-drivers/liboneiosdrivers.a ;;
	*) exit 2 ;;
esac
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
put() { [ -f "$1" ] || { echo "missing $1"; exit 2; }; cp "$1" "$2"; echo "arch $(basename "$2") $(sha256sum "$2" | cut -c1-16)"; }
put "$NETA" "$B/oneios-net/liboneiosnet.a"
put "$HIDA" "$B/oneios-hid/liboneioshid.a"
put "$STOA" "$B/oneios-hosted-storage/liboneioshostedstorage.a"
put "$BBA" "$B/oneios-baseband/liboneiosbaseband.a"
put "$AUA" "$B/oneios-audio/liboneiosaudio.a"
put "$DISPA" "$B/native-legacy-display/libNativeLegacyDisplay.late.a"
put "$DRVA" "$B/oneios-drivers/liboneiosdrivers.a"
OBJS="osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo
 bsd/DEVELOPMENT/systemcalls.o bsd/DEVELOPMENT/kern_exec.o bsd/DEVELOPMENT/kern_mib.o bsd/DEVELOPMENT/vfs_syscalls.o
 bsd/DEVELOPMENT/vfs_vnops.o iokit/DEVELOPMENT/IORegistryEntry.cpo iokit/DEVELOPMENT/IOUserClient.cpo
 iokit/DEVELOPMENT/IOKitBSDInit.cpo libkern/DEVELOPMENT/corecrypto_aes.o"
for o in $OBJS; do
	src=$LOWO/$o
	[ -f "$E8/$o" ] && src=$E8/$o
	[ "$WHAT" = new ] && [ -f "$M/obj-new/$o" ] && src=$M/obj-new/$o
	cp -p "$src" "$O/$o"          # -p: the linker records each object's modification time (the debug map)
	echo "obj $o $(sha256sum "$O/$o" | cut -c1-16) ($src)"
done
export LINKARCHIVES_FILE=$NOPC/work/stub1/linkarchives
export OUTPATH=$O/stub/mach.development.bcm2837.unstripped.noctf
export NOCMP=1
bash "$HERE/relink-dev.sh" 2>&1 | grep -v "^+ " | cut -c1-200 | tail -4
cp "$OUTPATH" "$OUT/unstripped"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
cp "$OUT/unstripped" "$OUT/xnu.macho"
/root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
# the overlay's objects and archives = the build's again
for o in $OBJS; do cp -p "$LOWO/$o" "$O/$o"; done
for a in oneios-net/liboneiosnet.a oneios-hid/liboneioshid.a oneios-hosted-storage/liboneioshostedstorage.a oneios-baseband/liboneiosbaseband.a oneios-audio/liboneiosaudio.a native-legacy-display/libNativeLegacyDisplay.late.a oneios-drivers/liboneiosdrivers.a; do cp -p "$LOWB/$a" "$B/$a"; done
sha256sum "$OUT/xnu.macho"; ls -la "$OUT/xnu.macho"
if [ "$WHAT" = ctl8e ]; then
	if [ "$(sha256sum "$OUT/xnu.macho" | cut -c1-64)" = c53396be6103ea6c9f750ef6507156f926bce898fc14703d4b4db9c88d67f603 ]; then
		echo "CONTROL OK: byte for byte kit 8e7a90dc's kernel (c53396be...)"
	else echo "CONTROL FAILED: not kit 8e7a90dc's kernel"; exit 1; fi
fi
