#!/bin/bash
# The stubs (.tbd) of the watch's own libraries, for the link and for macho-check --platform watchos.
#
#   userland/metal/watch/watch-stubs.sh CACHE_DIR OUT
#
# CACHE_DIR: the folder of the watch's dyld_shared_cache_arm64e (with its subcaches, and for the stubs only the main
# file and the subcaches are read; the .symbols file is not needed). `oneios-tool ios tbds` makes the stubs from a shared
# cache but writes `arm64e-ios` for every target; the link for platform 4 and macho-check read `arm64e-watchos`, so the
# target is rewritten in place. tbd.json in OUT records the cache's UUID (the build record copies it).
set -euo pipefail
CACHE=${1:?cache folder} OUT=${2:?output folder}
TOOL=${ONEIOS_TOOL:?ONEIOS_TOOL}
[ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ] && { echo "watch-stubs: $OUT is not empty" >&2; exit 1; }
"$TOOL" ios tbds --cache "$CACHE" --out "$OUT"
find "$OUT" -name '*.tbd' -print0 | xargs -0 sed -i 's/arm64e-ios/arm64e-watchos/g'
echo "watch-stubs: $(find "$OUT" -name '*.tbd' | wc -l) stubs for arm64e-watchos in $OUT"
