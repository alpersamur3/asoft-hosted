#!/bin/bash
# liba7.dylib for arm64 iOS 7.0, on Linux without Xcode.   userland/shim7/build.sh [test|ios|all]
# Environment: OUT (/root/ios7/shim), CACHE (the iOS 7.1.2 arm64 dyld cache), IOS_SDK (headers only),
# IOS_LD (cctools ld64), CC (clang-23), BUILD_LOCK.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${OUT:-/root/ios7/shim}
CACHE=${CACHE:-/root/ios7/cache}
IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
CC=${CC:-clang-23}
LOCK=${BUILD_LOCK:-/root/asoft-build.lock}
mkdir -p "$OUT"

runtest() {
  flock "$LOCK" "$CC" -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all "$HERE/test/a7_test.c" -o "$OUT/a7_test"
  "$OUT/a7_test" | tee "$OUT/test.txt"
}

ios() {
  python3 "$HERE/tbds.py" "$CACHE" "$OUT/tbd"
  local ver
  ver=$("$IOS_LD" -v 2>&1 | sed -n 's/.*PROJECT:ld64-\([0-9.]*\).*/\1/p' | head -1)
  # -syslibroot is the stub tree alone, so the SDK's own stubs are never seen. ld64 signs ad hoc (-adhoc_codesign):
  # D:\ios7\tools\resign7.py replaces that LC_CODE_SIGNATURE.
  local objs=()
  for f in a7_hook a7_surface a7_display; do
    flock "$LOCK" "$CC" -target arm64-apple-ios7.0 -isysroot "$IOS_SDK" -Wno-incompatible-sysroot -Os -fvisibility=hidden \
      -Wall -Wextra -Wno-unused-parameter ${DEFS:-} -c "$HERE/$f.c" -o "$OUT/$f.o"
    objs+=("$OUT/$f.o")
  done
  flock "$LOCK" "$IOS_LD" -arch arm64 -dylib -ios_version_min 7.0 -syslibroot "$OUT/tbd" \
    -install_name /usr/lib/asoft7/slot8 -adhoc_codesign -no_fixup_chains -no_data_const -no_warn_inits -dead_strip \
    "${objs[@]}" -lSystem -framework IOKit -framework CoreFoundation -o "$OUT/liba7.dylib"
  check
}

check() {
  local f=$OUT/liba7.dylib h
  h=$(llvm-otool-23 -l "$f")
  grep -q 'LC_VERSION_MIN_IPHONEOS' <<<"$h" || { echo "no LC_VERSION_MIN_IPHONEOS" >&2; exit 1; }
  grep -q 'LC_DYLD_INFO' <<<"$h" || { echo "no LC_DYLD_INFO" >&2; exit 1; }
  grep -q 'LC_DYLD_CHAINED_FIXUPS' <<<"$h" && { echo "chained fixups" >&2; exit 1; }
  grep -q 'LC_CODE_SIGNATURE' <<<"$h" || { echo "no LC_CODE_SIGNATURE" >&2; exit 1; }
  grep -q '__thread' <<<"$h" && { echo "TLV sections" >&2; exit 1; }
  grep -E 'cmd LC_VERSION_MIN|cmd LC_DYLD_INFO|cmd LC_CODE_SIG|name /(usr|System)|version 7' <<<"$h"
  awk '/segname/ {s=$2} /^ *vmaddr/ {print s, $2}' <<<"$h" | sort -u
  [ "$(stat -c %s "$f")" -lt 921600 ] || { echo "over 900 KB" >&2; exit 1; }
  stat -c '%s bytes %n' "$f"
}

case "${1:-all}" in
  test) runtest ;; ios) ios ;; all) runtest; ios ;;
  *) echo "usage: userland/shim7/build.sh [test|ios|all]" >&2; exit 2 ;;
esac
