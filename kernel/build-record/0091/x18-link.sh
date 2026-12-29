#!/bin/bash
# Link of release kit 5499d836's kernel (appstore f63-link.sh "new": link9-new) with or without 0091's two objects.
#   c9     link9-new's inputs exactly             -> must be xnu.macho c7e1d4dd (kit 5499d836's)
#   new    + /root/asoft-x18/core-b (0091: machine_routines.o, pcb.o)
#   x18-ns.sh x18-link.sh c9|new
set -euo pipefail
WHAT=${1:?c9|new}
SC=/root/oneios-sync-1206/wt-appstore/tools/sapd/asoft/kernel/scripts
. $SC/env.inc
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
B=$W/tree/build
LOWB=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build
LOWO=$LOWB/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
RG=/root/oneios-sms-kernel/gen-new
K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a/objects
P=/root/asoft-x18
OUT=$P/link-$WHAT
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
 security/DEVELOPMENT/mac_vfs.o security/DEVELOPMENT/mac_file.o bsd/DEVELOPMENT/kern_exit.o
 osfmk/DEVELOPMENT/machine_routines.o osfmk/DEVELOPMENT/pcb.o"
for o in $OBJS; do
	src=$LOWO/$o
	[ -f $K6/$o ] && src=$K6/$o
	for c in core4-b core5-b core6-b core7-b core8-b core9-b; do [ -f $M/$c/$o ] && src=$M/$c/$o; done
	[ "$WHAT" = new ] && [ -f $P/core-b/$o ] && src=$P/core-b/$o
	cp -p "$src" "$O/$o"
	echo "obj $o $(sha256sum "$O/$o" | cut -c1-16) $src" >> "$OUT/inputs.txt"
done
grep "^obj" "$OUT/inputs.txt" | sed "s#$LOWO.*#(the build's)#; s#$K6.*#(kit 8b7c683a)#; s#$M/#(appstore) #; s#$P/#(0091) #"
export LINKARCHIVES_FILE=$NOPC/work/stub1/linkarchives
export OUTPATH=$O/stub/mach.development.bcm2837.unstripped.noctf
export NOCMP=1
bash "$SC/relink-dev.sh" 2>&1 | grep -v "^+ " | cut -c1-200 | tail -3
cp "$OUTPATH" "$OUT/unstripped"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
cp "$OUT/unstripped" "$OUT/xnu.macho"
/root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
for o in $OBJS; do cp -p "$LOWO/$o" "$O/$o"; done
for a in oneios-net/liboneiosnet.a oneios-hid/liboneioshid.a oneios-hosted-storage/liboneioshostedstorage.a oneios-baseband/liboneiosbaseband.a oneios-audio/liboneiosaudio.a native-legacy-display/libNativeLegacyDisplay.late.a oneios-drivers/liboneiosdrivers.a; do cp -p "$LOWB/$a" "$B/$a"; done
rm -f "$OUT/unstripped"
sha256sum "$OUT/xnu.macho"
if [ "$WHAT" = c9 ]; then
	[ "$(sha256sum "$OUT/xnu.macho" | cut -c1-64)" = c7e1d4dd4e666c7fa23ef81ebc72ef793f73e84e0bb15e27064e9d6fc5007c8b ] \
	  && echo "CONTROL OK: byte for byte kit 5499d836's xnu.macho (c7e1d4dd)" || { echo "CONTROL FAILED: not c7e1d4dd"; exit 1; }
fi
