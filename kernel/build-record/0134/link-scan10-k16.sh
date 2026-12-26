#!/bin/bash
# The watch kernel's link, as /root/asoft-watch/k14/link14.sh did it (same relink-dev.sh, seal, hosted-fixup, seal), with its inputs
# made again now that /root/asoft-kernel-nopc, /root/oneios-sms-kernel and /root/oneios-sync-1206 are gone:
#   archives   gen15-ctl (k14's, regenerated: each equals the hash k14's link recorded) and HIDGEN's oneios-hid
#   objects    core15 (the appstore line's objects, regenerated), the watch's own core-b/c, k12/objs, wc-kern14, x18 (as k14)
#   stub       corecrypto_stub.c built as s60-build-stub.sh did
#   ns15.sh link15.sh NAME HIDGEN          e.g.  ns16.sh link16.sh k16 /root/asoft-watch/gen15-crown /root/asoft-watch/gen15-ctl   (control: must be k14's xnu.macho)
HERE=/root/wt/scan10-watch-k16/kernel/build-record/0133
set -euo pipefail
WHAT=${1:?name}
HIDGEN=${2:?folder with oneios-hid/liboneioshid.a}
OUTROOT=${3:-/root/asoft-watch/k16s10}
SC=/root/asoft-watch/scripts
. $SC/env.inc
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
B=$W/tree/build
GEN=/root/asoft-watch/gen15-ctl
CORE=/root/asoft-watch/core16
OUTD=/root/asoft-watch
P=/root/asoft-x18
OUT=$OUTROOT/link-$WHAT
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
put() { [ -f "$1" ] || { echo "missing $1"; exit 2; }; cp "$1" "$2"; echo "arch $(basename "$2") $(sha256sum "$2" | cut -c1-16)" | tee -a "$OUT/inputs.txt"; }
put $GEN/oneios-net/liboneiosnet.a "$B/oneios-net/liboneiosnet.a"
put $HIDGEN/oneios-hid/liboneioshid.a "$B/oneios-hid/liboneioshid.a"
put $GEN/oneios-hosted-storage/liboneioshostedstorage.a "$B/oneios-hosted-storage/liboneioshostedstorage.a"
put $GEN/oneios-baseband/liboneiosbaseband.a "$B/oneios-baseband/liboneiosbaseband.a"
put $GEN/oneios-audio/liboneiosaudio.a "$B/oneios-audio/liboneiosaudio.a"
put ${DISPLAY_A:-$OUTD/gen-k9w/native-legacy-display/libNativeLegacyDisplay.late.a} "$B/native-legacy-display/libNativeLegacyDisplay.late.a"
put $GEN/oneios-drivers/liboneiosdrivers.a "$B/oneios-drivers/liboneiosdrivers.a"
# object -> where k14 took it from
declare -A SRC=(
 [osfmk/DEVELOPMENT/vm_map.o]=$CORE [osfmk/DEVELOPMENT/hosted_user.o]=$CORE [bsd/DEVELOPMENT/kern_sysctl.o]=$CORE
 [iokit/DEVELOPMENT/IOPMrootDomain.cpo]=$CORE [bsd/DEVELOPMENT/systemcalls.o]=$CORE [bsd/DEVELOPMENT/kern_exec.o]=$OUTD/core-c
 [bsd/DEVELOPMENT/kern_mib.o]=$CORE [bsd/DEVELOPMENT/vfs_syscalls.o]=$CORE [bsd/DEVELOPMENT/vfs_vnops.o]=$CORE
 [iokit/DEVELOPMENT/IORegistryEntry.cpo]=$CORE [iokit/DEVELOPMENT/IOUserClient.cpo]=$CORE [iokit/DEVELOPMENT/IOKitBSDInit.cpo]=$OUTD/core-b
 [libkern/DEVELOPMENT/corecrypto_aes.o]=$CORE [security/DEVELOPMENT/mac_base.o]=/root/wc-kern14/new [bsd/DEVELOPMENT/kern_descrip.o]=$CORE
 [bsd/DEVELOPMENT/kern_mman.o]=$OUTD/core-e-a [security/DEVELOPMENT/mac_vfs.o]=$CORE [security/DEVELOPMENT/mac_file.o]=$CORE
 [bsd/DEVELOPMENT/kern_exit.o]=$CORE [osfmk/DEVELOPMENT/machine_routines.o]=$P/core-b [osfmk/DEVELOPMENT/pcb.o]=$P/core-b
 [bsd/DEVELOPMENT/oneios_hosted_root.o]=$OUTD/core-b [bsd/DEVELOPMENT/kern_memorystatus.o]=$OUTD/k12/objs [osfmk/DEVELOPMENT/vm_user.o]=$O
 [osfmk/DEVELOPMENT/vm_resident.o]=$OUTD/k12/objs [osfmk/DEVELOPMENT/vm_pageout.o]=$OUTD/k12/objs )
OBJS="osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo
 bsd/DEVELOPMENT/systemcalls.o bsd/DEVELOPMENT/kern_exec.o bsd/DEVELOPMENT/kern_mib.o bsd/DEVELOPMENT/vfs_syscalls.o
 bsd/DEVELOPMENT/vfs_vnops.o iokit/DEVELOPMENT/IORegistryEntry.cpo iokit/DEVELOPMENT/IOUserClient.cpo
 iokit/DEVELOPMENT/IOKitBSDInit.cpo libkern/DEVELOPMENT/corecrypto_aes.o
 security/DEVELOPMENT/mac_base.o bsd/DEVELOPMENT/kern_descrip.o bsd/DEVELOPMENT/kern_mman.o
 security/DEVELOPMENT/mac_vfs.o security/DEVELOPMENT/mac_file.o bsd/DEVELOPMENT/kern_exit.o
 osfmk/DEVELOPMENT/machine_routines.o osfmk/DEVELOPMENT/pcb.o bsd/DEVELOPMENT/oneios_hosted_root.o bsd/DEVELOPMENT/kern_memorystatus.o osfmk/DEVELOPMENT/vm_user.o osfmk/DEVELOPMENT/vm_resident.o osfmk/DEVELOPMENT/vm_pageout.o"
for o in $OBJS; do
	src=${SRC[$o]}/$o
	[ -f "$src" ] || { echo "missing $src"; exit 2; }
	[ "${SRC[$o]}" = "$O" ] || cp -p "$src" "$O/$o"
	echo "obj $o $(sha256sum "$O/$o" | cut -c1-16) $src" >> "$OUT/inputs.txt"
done
# A linked kernel records each object's modification time (the N_OSO debug stabs): k14's objects of the appstore line were compiled on
# 2026-12-07, mine today. The 16 whose time differs from k14's get k14's (read from k14's xnu.macho), so that the link is the same bytes.
while read -r mtime rel; do touch -d "@$mtime" "$O/$rel"; done < $HERE/oso-mtimes.txt
# the corecrypto stand-in (s60-build-stub.sh)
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
bash "$SC/relink-dev.sh" 2>&1 | grep -v "^+ " | cut -c1-200 | tail -3
cp "$OUTPATH" "$OUT/unstripped"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
cp "$OUT/unstripped" "$OUT/xnu.macho"
/root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
rm -f "$OUT/unstripped"
sha256sum "$OUT/xnu.macho"
