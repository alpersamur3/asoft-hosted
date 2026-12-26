#!/bin/bash
# The stubs (.tbd) of the visionOS image's own libraries, for the link and for macho-check --platform xros.
#
#   userland/metal/vision/xros-stubs.sh CACHE_DIR OUT
#
# CACHE_DIR: the folder of the visionOS image's dyld_shared_cache_arm64e (System/Library/Caches/com.apple.dyld of the OS volume,
# with its subcaches; for the stubs only the main file and the subcaches are read, the .symbols file is not needed). `oneios-tool
# ios tbds` makes the stubs from a shared cache but writes `arm64e-ios` for every target; the link for platform 11 and
# macho-check read `arm64e-xros`, so the target is rewritten in place. tbd.json in OUT records the cache's UUID (build.sh
# compares it with the hooks file's cache_uuid; the build record copies it).
set -euo pipefail
CACHE=${1:?cache folder} OUT=${2:?output folder}
TOOL=${ONEIOS_TOOL:?ONEIOS_TOOL}
[ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ] && { echo "xros-stubs: $OUT is not empty" >&2; exit 1; }
"$TOOL" ios tbds --cache "$CACHE" --out "$OUT"
find "$OUT" -name '*.tbd' -print0 | xargs -0 sed -i 's/arm64e-ios/arm64e-xros/g'
# A framework whose stub is only under Versions/A (IOKit) is not found by ld64 at the framework's top level, which falls back to the
# SDK's own stub (built for macOS): an error for platform 11, where it is only a warning for iOS and watchOS. Link it there.
for d in $(find "$OUT" -type d -name '*.framework'); do
  b=$(basename "$d" .framework)
  if [ ! -e "$d/$b.tbd" ] && [ -f "$d/Versions/A/$b.tbd" ]; then ln -s "Versions/A/$b.tbd" "$d/$b.tbd"; echo "xros-stubs: $b.framework/$b.tbd -> Versions/A"; fi
done
echo "xros-stubs: $(find "$OUT" -name '*.tbd' | wc -l) stubs for arm64e-xros in $OUT"
