#!/bin/bash
# One archive of the kit, generated in my overlay of the PC build tree with a given tool and a given source tree whose
# folder is bound over the original absolute path (only in this private namespace; /root/work/oneios is only read).
#   ns.sh g01-gen.sh hid|storage|baseband|audio|display|drivers TOOL SRCTREE TAG [REF.a]
# Output: $M/gen-TAG/<archive dir>; the overlay's build folder goes back to the build's afterwards.
set -euo pipefail
A=$1 TOOL=$2 SRC=$3 TAG=$4 REF=${5:-}
. "$(dirname "$0")/env.inc"
REPO=/root/work/oneios
LOWB=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build
case $A in
	hid) P=hid; B=oneios-hid; L=liboneioshid.a ;;
	storage) P=storage; B=oneios-hosted-storage; L=liboneioshostedstorage.a ;;
	baseband) P=baseband; B=oneios-baseband; L=liboneiosbaseband.a ;;
	audio) P=audio; B=oneios-audio; L=liboneiosaudio.a ;;
	display) P=display; B=native-legacy-display; L=libNativeLegacyDisplay.late.a ;;
	drivers) P=; B=oneios-drivers; L=liboneiosdrivers.a ;;
	*) exit 2 ;;
esac
S=$W/tree/build/$B
OUT=$M/gen-$TAG/$B
before=$(cd $REPO && git status --porcelain | md5sum)
if [ -n "$P" ]; then mount --bind "$SRC/kernel/patches/oneios-hosted/$P" "$REPO/kernel/patches/oneios-hosted/$P"
else mount --bind "$SRC/drivers" "$REPO/drivers"; fi
shims=()
for s in xcrun plutil codesign csh; do shims+=(--ro-bind "$T/unixnu/usrbin/$s" "/usr/bin/$s"); done
mkdir -p "$M/gen-$TAG"; rm -rf "$OUT"
rc=0
if [ -n "$P" ]; then
	( cd "$W/tree" && bwrap --dev-bind / / --overlay-src /usr/bin --tmp-overlay /usr/bin "${shims[@]}" -- "$TOOL" kernel gen "$A" ) > "$M/gen-$TAG/$A.log" 2>&1 || rc=$?
else
	( cd "$REPO" && bwrap --dev-bind / / --overlay-src /usr/bin --tmp-overlay /usr/bin "${shims[@]}" -- "$TOOL" kernel drivers --records "$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837" --out "$S" --repo "$REPO" ) > "$M/gen-$TAG/$A.log" 2>&1 || rc=$?
fi
[ "$rc" = 0 ] || { echo "$A: GEN FAILED rc $rc"; cut -c1-300 "$M/gen-$TAG/$A.log" | tail -20; }
cp -a "$S" "$OUT"
rm -rf "$S"; cp -a "$LOWB/$B" "$S"        # the overlay's folder = the build's again
if [ -n "$P" ]; then umount "$REPO/kernel/patches/oneios-hosted/$P"; else umount "$REPO/drivers"; fi
after=$(cd $REPO && git status --porcelain | md5sum)
[ "$before" = "$after" ] || echo "$A: WARNING the OneiOS tree's git status changed"
[ "$rc" = 0 ] || exit "$rc"
h=$(sha256sum "$OUT/$L" | cut -c1-64)
if [ -n "$REF" ]; then
	r=$(sha256sum "$REF" | cut -c1-64)
	[ "$h" = "$r" ] && echo "$A ($TAG): $L ${h:0:16} = reference ${r:0:16} OK" || echo "$A ($TAG): $L ${h:0:16} DIFFERS from reference ${r:0:16}"
else echo "$A ($TAG): $L ${h:0:16}"; fi
