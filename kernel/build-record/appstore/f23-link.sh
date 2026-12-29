#!/bin/bash
# Combined kit link: the rooted line's renamed archives (gen-new) + net, and
#   c4     the combined kit's objects (core4-b, kit 8b7c683a's, the build's) -> must be the combined kit's xnu.macho 77a7b414
#   new    + $M/core5-b (0085: kern_exec, mac_vfs, mac_file)
#   ns.sh f03-link.sh c4|new
set -euo pipefail
WHAT=${1:?c4|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
B=$W/tree/build
LOWB=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build
LOWO=$LOWB/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
RG=/root/oneios-sms-kernel/gen-new; RN=/root/oneios-sms-kernel/obj-new
K4=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k4-8e7a90dc/objects; K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a/objects
OUT=$M/link5-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
put() { [ -f "$1" ] || { echo "missing $1"; exit 2; }; cp "$1" "$2"; echo "arch $(basename "$2") $(sha256sum "$2" | cut -c1-16)" | tee -a "$OUT/inputs.txt"; }
put $NOPC/wifi-ts/patched.a "$B/oneios-net/liboneiosnet.a"
put $RG/oneios-hid/liboneioshid.a "$B/oneios-hid/liboneioshid.a"
put $RG/oneios-hosted-storage/liboneioshostedstorage.a "$B/oneios-hosted-storage/liboneioshostedstorage.a"
put $RG/oneios-baseband/liboneiosbaseband.a "$B/oneios-baseband/liboneiosbaseband.a"
put $RG/oneios-audio/liboneiosaudio.a "$B/oneios-audio/liboneiosaudio.a"
put $RG/native-legacy-display/libNativeLegacyDisplay.late.a "$B/native-legacy-display/libNativeLegacyDisplay.late.a"
put $RG/oneios-drivers/liboneiosdrivers.a "$B/oneios-drivers/liboneiosdrivers.a"
OBJS="osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo
 bsd/DEVELOPMENT/systemcalls.o bsd/DEVELOPMENT/kern_exec.o bsd/DEVELOPMENT/kern_mib.o bsd/DEVELOPMENT/vfs_syscalls.o
 bsd/DEVELOPMENT/vfs_vnops.o iokit/DEVELOPMENT/IORegistryEntry.cpo iokit/DEVELOPMENT/IOUserClient.cpo
 iokit/DEVELOPMENT/IOKitBSDInit.cpo libkern/DEVELOPMENT/corecrypto_aes.o
 security/DEVELOPMENT/mac_base.o bsd/DEVELOPMENT/kern_descrip.o bsd/DEVELOPMENT/kern_mman.o
 security/DEVELOPMENT/mac_vfs.o security/DEVELOPMENT/mac_file.o"
for o in $OBJS; do
	src=$LOWO/$o
	case $WHAT in
		c4) [ -f $K6/$o ] && src=$K6/$o; [ -f $M/core4-b/$o ] && src=$M/core4-b/$o ;;
		new) [ -f $K6/$o ] && src=$K6/$o; [ -f $M/core4-b/$o ] && src=$M/core4-b/$o; [ -f $M/core5-b/$o ] && src=$M/core5-b/$o ;;
	esac
	cp -p "$src" "$O/$o"
	echo "obj $o $(sha256sum "$O/$o" | cut -c1-16) $src" >> "$OUT/inputs.txt"
done
grep "^obj" "$OUT/inputs.txt" | sed "s#$LOWO.*#(the build's)#; s#$K4.*#(kit 8e7a90dc)#; s#$K6.*#(kit 8b7c683a)#; s#$RN.*#(rooted obj-new)#; s#$M.*#(mine)#"
export LINKARCHIVES_FILE=$NOPC/work/stub1/linkarchives
export OUTPATH=$O/stub/mach.development.bcm2837.unstripped.noctf
export NOCMP=1
bash "$HERE/relink-dev.sh" 2>&1 | grep -v "^+ " | cut -c1-200 | tail -3
cp "$OUTPATH" "$OUT/unstripped"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
cp "$OUT/unstripped" "$OUT/xnu.macho"
/root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
# the overlay's objects and archives = the build's again
for o in $OBJS; do cp -p "$LOWO/$o" "$O/$o"; done
for a in oneios-net/liboneiosnet.a oneios-hid/liboneioshid.a oneios-hosted-storage/liboneioshostedstorage.a oneios-baseband/liboneiosbaseband.a oneios-audio/liboneiosaudio.a native-legacy-display/libNativeLegacyDisplay.late.a oneios-drivers/liboneiosdrivers.a; do cp -p "$LOWB/$a" "$B/$a"; done
sha256sum "$OUT/xnu.macho"; ls -la "$OUT/xnu.macho"
if [ "$WHAT" = c4 ]; then
	[ "$(sha256sum "$OUT/xnu.macho" | cut -c1-64)" = 77a7b4141a1732679de7513b609bf3836a3ed3e53f22dafe0cb8d091d3e644a3 ] \
	  && echo "CONTROL OK: byte for byte the combined kit 6feaacd8 (xnu 77a7b414...)" || { echo "CONTROL FAILED: not 77a7b414"; exit 1; }
fi
