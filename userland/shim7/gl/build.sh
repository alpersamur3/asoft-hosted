#!/bin/bash
# GLAsoft7: iOS 7's GLEngine.bundle replaced by a shim over a7gl (userland/gl7 of the asoft/ios7-gl work).
#   userland/shim7/gl/build.sh [test|ios|all]
# Environment: OUT (/root/ios7/shim/gl), GL7 (/root/ios7/gl: a7gl's build), A7GL_DIR (folder of a7gl.h),
# CACHE, GLTABLE, IOS_SDK, IOS_LD, CC, BUILD_LOCK.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${OUT:-/root/ios7/shim/gl}
GL7=${GL7:-/root/ios7/gl}
A7GL_DIR=${A7GL_DIR:-/root/wt/ios7-gl/userland/gl7}
CACHE=${CACHE:-/root/ios7/cache}
GLTABLE=${GLTABLE:-/mnt/d/ios7/re/gltable.json}
IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
CC=${CC:-clang-23}
LOCK=${BUILD_LOCK:-/root/asoft-build.lock}
INC=$GL7/mesa/include          # only headers: without a7gl's checkout those of the tree it is cloned from
[ -d "$INC" ] || INC=${MESA_BASE:-/root/asoft-ios16/metal/work/root/.cache/mesa-work}/include
mkdir -p "$OUT/gen"

gen() { python3 "$HERE/gen_thunks.py" "$GLTABLE" "$INC" "$OUT/gen" | tee "$OUT/thunks.txt"; }

runtest() {
  gen
  python3 "$HERE/test/qc_shaders.py" "$CACHE" "$OUT/qc_shaders.bin"
  local lib=$GL7/host/src/a7gl
  # GL headers from the Mesa tree only: -idirafter keeps the system's own ahead of its other headers
  flock "$LOCK" "$CC" -O1 -g -Wall -Wextra -Wno-unused-parameter -Werror -I"$HERE" -I"$OUT/gen" -I"$A7GL_DIR" -idirafter "$INC" \
      "$HERE/a7engine.c" "$OUT/gen/a7thunks.c" "$HERE/test/a7_engine_test.c" -L"$lib" -la7gl -lpthread \
      -Wl,-rpath,"$lib" -o "$OUT/a7_engine_test"
  ASOFT7_GL=soft "$OUT/a7_engine_test" "$OUT/qc_shaders.bin" 2>&1 | tee "$OUT/test.txt"
}

ios() {
  gen
  DSC7_DIR=${DSC7_DIR:-/mnt/d/ios7/tools} python3 "$HERE/../tbds.py" "$CACHE" "$OUT/tbd" >"$OUT/tbds.log"
  local cc=("$CC" -target arm64-apple-ios7.0 -isysroot "$IOS_SDK" -Wno-incompatible-sysroot -Os -fvisibility=hidden
            -femulated-tls -fblocks -Wall -Wextra -Wno-unused-parameter -I"$HERE" -I"$OUT/gen" -I"$A7GL_DIR" -idirafter "$INC")
  local objs=()
  for f in "$HERE/a7engine.c" "$HERE/a7plat_ios.c" "$OUT/gen/a7thunks.c"; do
    local o=$OUT/$(basename "${f%.c}").o
    flock "$LOCK" "${cc[@]}" -c "$f" -o "$o"
    objs+=("$o")
  done
  local ld=("$IOS_LD" -arch arm64 -dylib -ios_version_min 7.0 -syslibroot "$OUT/tbd"
            -install_name /System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle/GLAsoft7
            -adhoc_codesign -no_fixup_chains -no_data_const -no_warn_inits -dead_strip -x -exported_symbol '_gli*')
  local libs=(-lSystem -framework IOKit -framework CoreFoundation -framework IOSurface -F"$OUT/tbd/System/Library/PrivateFrameworks")
  if [ -f "$GL7/out/liba7gl.a" ]; then
    # what a7gl's own trial link needs on top (userland/gl7/build.sh link): its compat object is in the archive
    flock "$LOCK" "${ld[@]}" "${objs[@]}" -force_load "$GL7/out/liba7gl.a" "${libs[@]}" -lc++ -lc++abi -lobjc -lz \
        -o "$OUT/GLAsoft7"
    local size; size=$(stat -c %s "$OUT/GLAsoft7"); echo "$size bytes $OUT/GLAsoft7"
    [ "$size" -lt $((48 * 1024 * 1024)) ] || { echo "over 48 MB" >&2; exit 1; }
  else
    # no archive yet: prove that everything but a7gl resolves against iOS 7
    printf 'int a7gl_init(void){return -1;}\n' >"$OUT/a7gl_stub.c"
    for s in a7gl_describe a7gl_context_create a7gl_context_destroy a7gl_make_current a7gl_get_proc \
             a7gl_bind_surface_texture a7gl_bind_surface_renderbuffer a7gl_flush; do
      printf 'long %s(void){return 0;}\n' "$s" >>"$OUT/a7gl_stub.c"
    done
    flock "$LOCK" "$CC" -target arm64-apple-ios7.0 -c "$OUT/a7gl_stub.c" -o "$OUT/a7gl_stub.o"
    flock "$LOCK" "${ld[@]}" "${objs[@]}" "$OUT/a7gl_stub.o" "${libs[@]}" -o "$OUT/GLAsoft7.nomesa"
    echo "no $GL7/out/liba7gl.a yet: trial link with a stub a7gl only ($OUT/GLAsoft7.nomesa, not usable)"
  fi
}

case "${1:-all}" in
  test) runtest ;; ios) ios ;; all) runtest; ios ;;
  *) echo "usage: userland/shim7/gl/build.sh [test|ios|all]" >&2; exit 2 ;;
esac
