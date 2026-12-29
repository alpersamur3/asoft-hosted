#!/bin/bash
# Link the stand-in kernel (corecrypto = the 739-byte stub) with OUR three archives of the pinned kit (Wi-Fi TIMESTAMP net,
# side-button hid, unmap storage) a given display archive and a given drivers archive (k05-drivers.sh); seal, hosted-fixup, seal (as discard/c03-link.sh).
#   d49       kit d49dee37's display and drivers archives and its four objects -> must be its kernel 3bf4a0c0... byte for byte
#   new       the same + kern_exec.o with hosted 0082 (core-new)
#   ns.sh k03-link.sh d49|new
set -euo pipefail
WHAT=${1:?d49|new}
HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/env.inc"
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
OUT=$M/link-$WHAT
DRVLOW=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/oneios-drivers/liboneiosdrivers.a
case $WHAT in
	d49|new) DISPA=$M/display-built/libNativeLegacyDisplay.late.a; DRVA=$M/drivers-new/liboneiosdrivers.a ;;
	*) exit 2 ;;
esac
NETA=$NOPC/wifi-ts/patched.a; HIDA=$NOPC/btn/hid-new/liboneioshid.a; STOA=$NOPC/discard/storage-built/liboneioshostedstorage.a
for f in "$NETA" "$HIDA" "$STOA" "$DISPA" "$DRVA"; do [ -f "$f" ] || { echo "missing $f"; exit 2; }; done
echo "net $(sha256sum "$NETA" | cut -c1-8) hid $(sha256sum "$HIDA" | cut -c1-8) storage $(sha256sum "$STOA" | cut -c1-8) display ($WHAT) $(sha256sum "$DISPA" | cut -c1-8) drivers ($WHAT) $(sha256sum "$DRVA" | cut -c1-8)"
rm -rf "$OUT"; mkdir -p "$OUT" "$O/stub"
cp "$NETA" "$W/tree/build/oneios-net/liboneiosnet.a"
cp "$HIDA" "$W/tree/build/oneios-hid/liboneioshid.a"
cp "$STOA" "$W/tree/build/oneios-hosted-storage/liboneioshostedstorage.a"
cp "$DISPA" "$D/libNativeLegacyDisplay.late.a"
cp "$DRVA" "$W/tree/build/oneios-drivers/liboneiosdrivers.a"
# XNU-proper objects (k07-core.sh): control = the build's own, new = $M/core-new when it exists
LOWO=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
for o in osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo iokit/DEVELOPMENT/IOUserClient.cpo bsd/DEVELOPMENT/kern_exec.o; do
	src=$LOWO/$o
	if [ -f "$M/core-d49/$o" ]; then src=$M/core-d49/$o; fi
	if [ "$WHAT" = new ] && [ -f "$M/core-new/$o" ]; then src=$M/core-new/$o; fi
	cp -p "$src" "$O/$o"          # -p: the linker records each object's modification time (the debug map), so the build's must keep theirs
	echo "core $o $(sha256sum "$O/$o" | cut -c1-8) $([ "$src" = "$LOWO/$o" ] && echo "(the build's)" || echo "($src)")"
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
sha256sum "$OUT/xnu.macho"; ls -la "$OUT/xnu.macho"
if [ "$WHAT" = d49 ]; then
	if [ "$(sha256sum "$OUT/xnu.macho" | cut -c1-64)" = 3bf4a0c0d9428d1ed569e3720806f1cb762c1303e32d54c6c2d3597a850c932a ]; then
		echo "CONTROL OK: byte for byte kit d49dee37's kernel (3bf4a0c0...)"
	else echo "CONTROL FAILED: not the pinned kernel"; exit 1; fi
fi
