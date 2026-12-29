#!/bin/bash
# liboneiosdrivers.a (drivers/ of the repository: bridge, haptics, bluetooth, brightness, battery, thermal, camera).
#   control   the build's own drivers/ with the build's tool  -> must be byte for byte the build's archive (0d7cf097...)
#   new       MY drivers/ (src/drivers, bound over the original absolute path in this private namespace) with my tool
#   ns.sh k05-drivers.sh control|new
set -euo pipefail
WHAT=${1:?control|new}
. "$(dirname "$0")/env.inc"
REPO=/root/work/oneios
REC=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
OUT=$W/tree/build/oneios-drivers
LOW=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/oneios-drivers
case $WHAT in
	control) TOOL=$REPO/tools/oneios-tool/target/release/oneios-tool ;;
	new) TOOL=$M/bin/oneios-tool; mount --bind "$M/src/drivers" "$REPO/drivers" ;;
	*) exit 2 ;;
esac
before=$(cd $REPO && git status --porcelain | md5sum)
shims=()
for s in xcrun plutil codesign csh; do shims+=(--ro-bind "$T/unixnu/usrbin/$s" "/usr/bin/$s"); done
rc=0
( cd "$REPO" && bwrap --dev-bind / / --overlay-src /usr/bin --tmp-overlay /usr/bin "${shims[@]}" -- "$TOOL" kernel drivers --records "$REC" --out "$OUT" --repo "$REPO" ) > "$M/drivers-$WHAT.log" 2>&1 || rc=$?
cut -c1-300 "$M/drivers-$WHAT.log" | tail -8
[ "$WHAT" = new ] && umount "$REPO/drivers"
after=$(cd $REPO && git status --porcelain | md5sum)
[ "$before" = "$after" ] && echo "the OneiOS tree: git status unchanged by the run"
[ "$rc" = 0 ] || { echo "DRIVERS FAILED rc $rc"; exit "$rc"; }
rm -rf "$M/drivers-$WHAT"; cp -a "$OUT" "$M/drivers-$WHAT"
for f in "$LOW"/objects/* ; do b=$(basename "$f"); cmp -s "$f" "$OUT/objects/$b" && echo "same     $b" || echo "CHANGED  $b"; done
sha256sum "$OUT/liboneiosdrivers.a" | cut -c1-64
if [ "$WHAT" = control ]; then
	[ "$(sha256sum "$OUT/liboneiosdrivers.a" | cut -c1-64)" = "$(sha256sum "$LOW/liboneiosdrivers.a" | cut -c1-64)" ] && echo "CONTROL OK: byte for byte the build's liboneiosdrivers.a" || { echo "CONTROL FAILED"; exit 1; }
fi
