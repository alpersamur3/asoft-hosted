#!/bin/bash
# Control: the UNMODIFIED tool binary of the 2026-11-19 build (/root/work/oneios/tools/oneios-tool/target/release/oneios-tool,
# 2ac45f1e...) runs `kernel gen display` again in my overlay of the build tree, against the OneiOS working tree as it is.
# Every file of build/native-legacy-display must be byte for byte the build's, or the display sources are not what the
# pinned kernel was made from.      ns.sh k01-control.sh
set -euo pipefail
. "$(dirname "$0")/env.inc"
TOOL=/root/work/oneios/tools/oneios-tool/target/release/oneios-tool
before=$(cd /root/work/oneios && git status --porcelain | md5sum)
gen_display "$TOOL" 2>&1 | cut -c1-400 | tail -8
after=$(cd /root/work/oneios && git status --porcelain | md5sum)
[ "$before" = "$after" ] && echo "the OneiOS tree: git status unchanged by the run"
bad=0; n=0
for f in "$DLOW"/*; do
	b=$(basename "$f"); n=$((n + 1))
	if cmp -s "$f" "$D/$b"; then :; else echo "DIFFERS: $b"; bad=$((bad + 1)); fi
done
for f in "$D"/*; do [ -e "$DLOW/$(basename "$f")" ] || { echo "NEW: $(basename "$f")"; bad=$((bad + 1)); }; done
[ "$bad" = 0 ] && echo "CONTROL OK: all $n files of build/native-legacy-display are byte for byte the build's"
sha256sum "$D/libNativeLegacyDisplay.late.a" | cut -c1-64
rm -rf "$M/display-control"; cp -a "$D" "$M/display-control"
