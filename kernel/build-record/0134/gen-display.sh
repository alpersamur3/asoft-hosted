#!/bin/bash
# One archive of the watch kernel, generated as /root/asoft-watch/scripts/g01-gen.sh does, from a kernel source worktree of the
# asoft-hosted layout (kernel/hosted-patches/<name>, drivers/) bound over the OneiOS repo's old paths.
#   ns15.sh gen15.sh hid|storage|baseband|audio|net|drivers TOOL WORKTREE TAG
# Output: /root/asoft-watch/gen15-TAG/<archive dir>; prints the archive's hash.
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
set -euo pipefail
A=$1 TOOL=$2 SRC=$3 TAG=$4
. /root/asoft-watch/scripts/genenv.inc
M=/root/asoft-watch
REPO=/root/work/oneios
case $A in
	display) P=display; B=native-legacy-display; L=libNativeLegacyDisplay.late.a ;;
	hid) P=hid; B=oneios-hid; L=liboneioshid.a ;;
	storage) P=storage; B=oneios-hosted-storage; L=liboneioshostedstorage.a ;;
	baseband) P=baseband; B=oneios-baseband; L=liboneiosbaseband.a ;;
	audio) P=audio; B=oneios-audio; L=liboneiosaudio.a ;;
	net) P=net; B=oneios-net; L=liboneiosnet.a ;;
	drivers) P=; B=oneios-drivers; L=liboneiosdrivers.a ;;
	*) exit 2 ;;
esac
S=$W/tree/build/$B
OUT=$M/gen15-$TAG/$B
before=$(cd $REPO && git status --porcelain | md5sum)
if [ -n "$P" ]; then mount --bind "$SRC/kernel/hosted-patches/$P" "$REPO/kernel/patches/oneios-hosted/$P"
else mount --bind "$SRC/kernel/drivers" "$REPO/drivers"; fi
shims=()
for s in xcrun plutil codesign csh; do shims+=(--ro-bind "$T/unixnu/usrbin/$s" "/usr/bin/$s"); done
mkdir -p "$M/gen15-$TAG"; rm -rf "$OUT"
rc=0
if [ -n "$P" ]; then
	( cd "$W/tree" && bwrap --dev-bind / / --overlay-src /usr/bin --tmp-overlay /usr/bin "${shims[@]}" -- "$TOOL" kernel gen "$A" ) > "$M/gen15-$TAG/$A.log" 2>&1 || rc=$?
else
	( cd "$REPO" && bwrap --dev-bind / / --overlay-src /usr/bin --tmp-overlay /usr/bin "${shims[@]}" -- "$TOOL" kernel drivers --records "$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837" --out "$S" --repo "$REPO" ) > "$M/gen15-$TAG/$A.log" 2>&1 || rc=$?
fi
[ "$rc" = 0 ] || { echo "$A: GEN FAILED rc $rc"; cut -c1-300 "$M/gen15-$TAG/$A.log" | tail -20; }
cp -a "$S" "$OUT"
if [ -n "$P" ]; then umount "$REPO/kernel/patches/oneios-hosted/$P"; else umount "$REPO/drivers"; fi
after=$(cd $REPO && git status --porcelain | md5sum)
[ "$before" = "$after" ] || echo "$A: WARNING the OneiOS tree's git status changed"
[ "$rc" = 0 ] || exit "$rc"
echo "$A ($TAG): $L $(sha256sum "$OUT/$L" | cut -c1-64)"
