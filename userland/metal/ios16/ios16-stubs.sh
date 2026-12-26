#!/bin/bash
# The stubs (.tbd) of iOS 16.7.16's own libraries (20H392, arm64), for the link and for `ios macho-check --arch arm64`.
#
#   userland/metal/ios16/ios16-stubs.sh CACHE_DIR OUT
#
# CACHE_DIR: the folder of the iPhone's dyld_shared_cache_arm64 with its subcaches (.01 ... .42, .dylddata, .dyldlinkedit; the
# main file's header names them). They are hard links in the root volume (System/Library/Caches/com.apple.dyld), found in the
# volume's "[HFS+ Private Data]" folder by their magic and named by the UUIDs of the main file's sub cache array; the .symbols
# file is not needed. `oneios-tool ios tbds` writes `arm64-ios` for a cache whose main file is not named ...arm64e, which is
# what the link for a plain arm64 target and macho-check read. tbd.json in OUT records the cache's UUID.
set -euo pipefail
CACHE=${1:?cache folder} OUT=${2:?output folder}
TOOL=${ONEIOS_TOOL:?ONEIOS_TOOL}
[ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ] && { echo "ios16-stubs: $OUT is not empty" >&2; exit 1; }
"$TOOL" ios tbds --cache "$CACHE" --out "$OUT"
grep -q 'arm64-ios' "$OUT/usr/lib/libSystem.B.tbd"
! grep -q 'arm64e' "$OUT/usr/lib/libSystem.B.tbd"
echo "ios16-stubs: $(find "$OUT" -name '*.tbd' | wc -l) stubs for arm64-ios in $OUT"
