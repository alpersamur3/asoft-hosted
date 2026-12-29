#!/bin/bash
# The new display archive: MY tool (built from /root/oneios-sync-kernel-1206/src) runs `kernel gen display` in my overlay
# of the build tree, with MY display patch folder bound over the original absolute path (only in this private namespace,
# so OneiOSDisplay.o carries the path the build's object carried).      ns.sh k02-gen.sh
set -euo pipefail
. "$(dirname "$0")/env.inc"
TOOL=$M/target/release/oneios-tool
DISP=/root/work/oneios/kernel/patches/oneios-hosted/display
before=$(cd /root/work/oneios && git status --porcelain | md5sum)
mount --bind "$M/src/kernel/patches/oneios-hosted/display" "$DISP"
cmp "$DISP/OneiOSDisplay.cpp" "$M/src/kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp" && echo "my OneiOSDisplay.cpp is the one at the original path"
rc=0
gen_display "$TOOL" > "$M/gen-display.log" 2>&1 || rc=$?
cut -c1-400 "$M/gen-display.log" | tail -12
umount "$DISP"
after=$(cd /root/work/oneios && git status --porcelain | md5sum)
[ "$before" = "$after" ] && echo "the OneiOS tree: git status unchanged by the run"
[ "$rc" = 0 ] || { echo "GEN FAILED rc $rc"; exit "$rc"; }
rm -rf "$M/display-built"; cp -a "$D" "$M/display-built"
echo "== against the build's build/native-legacy-display"
for f in "$DLOW"/* "$D"/*; do basename "$f"; done | sort -u | while read -r b; do
	if [ ! -e "$DLOW/$b" ]; then echo "NEW      $b"
	elif cmp -s "$DLOW/$b" "$D/$b"; then echo "same     $b"
	else echo "CHANGED  $b"; fi
done
sha256sum "$D/libNativeLegacyDisplay.late.a" | cut -c1-64
