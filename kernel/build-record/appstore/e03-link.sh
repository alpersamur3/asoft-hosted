#!/bin/bash
# Attempt 3 link on kit 8b7c683a (kernel-display-sync fcdefe2): its display + drivers archives and its four core objects
# (vm_map, hosted_user, kern_sysctl, IOPMrootDomain), our three pinned archives, and
#   control   no object of mine     -> must be byte for byte 8b7c683a's xnu.macho (95d3b1bb...)
#   new       + $M/core3-new (kern_exec, mac_base, kern_descrip, kern_mman)
#   ns.sh e03-link.sh control|new
set -euo pipefail
WHAT=${1:?control|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
OUT=$M/link3-$WHAT
DISPA=$K6/libNativeLegacyDisplay.late.a; DRVA=$K6/liboneiosdrivers.a
NETA=$NOPC/wifi-ts/patched.a; HIDA=$NOPC/btn/hid-new/liboneioshid.a; STOA=$NOPC/discard/storage-built/liboneioshostedstorage.a
for f in "$NETA" "$HIDA" "$STOA" "$DISPA" "$DRVA"; do [ -f "$f" ] || { echo "missing $f"; exit 2; }; done
echo "net $(sha256sum "$NETA" | cut -c1-8) hid $(sha256sum "$HIDA" | cut -c1-8) storage $(sha256sum "$STOA" | cut -c1-8) display $(sha256sum "$DISPA" | cut -c1-8) drivers $(sha256sum "$DRVA" | cut -c1-8)"
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
cp "$NETA" "$W/tree/build/oneios-net/liboneiosnet.a"
cp "$HIDA" "$W/tree/build/oneios-hid/liboneioshid.a"
cp "$STOA" "$W/tree/build/oneios-hosted-storage/liboneioshostedstorage.a"
cp "$DISPA" "$D/libNativeLegacyDisplay.late.a"
cp "$DRVA" "$W/tree/build/oneios-drivers/liboneiosdrivers.a"
LOWO=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
for o in osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo iokit/DEVELOPMENT/IOUserClient.cpo \
         bsd/DEVELOPMENT/kern_exec.o security/DEVELOPMENT/mac_base.o bsd/DEVELOPMENT/kern_descrip.o bsd/DEVELOPMENT/kern_mman.o; do
	src=$LOWO/$o
	[ -f "$K6/objects/$o" ] && src=$K6/objects/$o
	if [ "$WHAT" = new ] && [ -f "$M/core3-new/$o" ]; then src=$M/core3-new/$o; fi
	cp -p "$src" "$O/$o"          # -p: the linker records each object's modification time
	echo "core $o $(sha256sum "$O/$o" | cut -c1-16) from $src" >> "$OUT/inputs.txt"
done
sed "s#$LOWO#(the build's)#; s#$K6#(kit 8b7c683a)#; s#$M#(mine)#" "$OUT/inputs.txt"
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
	want=95d3b1bbf6b153be1916a4c3d58a069736c54699ac82b08b55e0f667c3043835
	if [ "$(sha256sum "$OUT/xnu.macho" | cut -c1-64)" = "$want" ]; then echo "CONTROL OK: byte for byte kit 8b7c683a's kernel 95d3b1bb..."
	else echo "CONTROL FAILED: wanted 95d3b1bb..."; exit 1; fi
fi
