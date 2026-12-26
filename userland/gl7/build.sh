#!/bin/bash
# a7gl: Mesa's GL state tracker + zink on Turnip + softpipe, for an arm64 iOS 7.0 dylib (and a Linux host test build).
#
#   userland/gl7/build.sh mesa     the patched Mesa checkout ($GL7/mesa): a --shared clone of the Turnip build's tree
#   userland/gl7/build.sh host     Linux build of liba7gl.so (softpipe + zink on the system Vulkan loader) and its test
#   userland/gl7/build.sh test     run the host test (softpipe; also zink on lavapipe when there is one)
#   userland/gl7/build.sh ios      stubs from the iOS 7 cache, liba7gl.a, trial link of liba7gl.dylib, checks
#   userland/gl7/build.sh all
#
# Environment (defaults suit this machine): GL7 (/root/ios7/gl), CACHE (the iOS 7.1.2 arm64 dyld cache),
# MESA_BASE (the patched Mesa tree the Turnip builds use), IOS_SDK (headers only), IOS_LD (ld64), ADRENO_ABI
# (folder of NativeAdrenoABI.h), JOBS (at most 6).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
GL7=${GL7:-/root/ios7/gl}
CACHE=${CACHE:-/root/ios7/cache}
MESA_BASE=${MESA_BASE:-/root/asoft-ios16/metal/work/root/.cache/mesa-work}
ADRENO_ABI=${ADRENO_ABI:-/root/asoft-ios16/metal/work/root/drivers/Adreno740}
export IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
export IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
export A7_TBD=$GL7/tbd
JOBS=${JOBS:-6}; [ "$JOBS" -le 6 ] || JOBS=6
export PATH="${METAL_VENV:-/root/asoft-macos/venv}/bin:$PATH"
LOCK=${BUILD_LOCK:-/root/asoft-build.lock}
MESA=$GL7/mesa
say() { echo "a7gl: $*"; }

# Options shared by both builds: GLES only, no window system, nothing that needs LLVM, shader caches or config files.
COMMON=(-Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=enabled -Dgles2=enabled
        -Dllvm=disabled -Dzstd=disabled -Dzlib=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dshader-cache=disabled -Dlibunwind=disabled
        -Dlmsensors=disabled -Dvalgrind=disabled -Dtools= -Dbuild-tests=false -Dvideo-codecs= -Dvulkan-layers=
        -Da7gl-src="$HERE")

mesa() {
  if [ ! -d "$MESA/.git" ]; then
    say "clone --shared $MESA_BASE -> $MESA"
    git clone -q --shared "$MESA_BASE" "$MESA"
    git -C "$MESA_BASE" diff HEAD --binary | git -C "$MESA" apply
    git -C "$MESA_BASE" ls-files --others --exclude-standard | while read -r f; do
      mkdir -p "$MESA/$(dirname "$f")"; cp "$MESA_BASE/$f" "$MESA/$f"
    done
    git -C "$MESA" add -A
    git -C "$MESA" -c user.name=base -c user.email=base@local commit -qm "base: the Turnip build's patches"
  fi
  if git -C "$MESA" diff --quiet && [ ! -d "$MESA/src/a7gl" ]; then
    for p in "$HERE"/patches/*.patch; do say "apply $(basename "$p")"; git -C "$MESA" apply "$p"; done
  fi
}

setup() { # dir, meson arguments...
  local dir=$1; shift
  if [ -f "$dir/build.ninja" ]; then
    local args=()
    while [ $# -gt 0 ]; do
      case "$1" in --cross-file) shift 2 ;; *) args+=("$1"); shift ;; esac
    done
    meson configure "$dir" "${args[@]}" >"$dir.configure.log" 2>&1 || { tail -20 "$dir.configure.log"; return 1; }
  else
    meson setup "$dir" "$MESA" --wrap-mode=nodownload "$@" >"$dir.configure.log" 2>&1 || { tail -30 "$dir.configure.log"; return 1; }
  fi
}

compile() { # dir, targets...
  local dir=$1; shift
  flock "$LOCK" ninja -C "$dir" -j"$JOBS" "$@" >"$dir.build.log" 2>&1 || {
    grep -E -m20 'error:|^FAILED|Undefined symbols|undefined reference' "$dir.build.log" || tail -30 "$dir.build.log"
    return 1; }
}

host() {
  mesa
  say "host build"
  CC=clang-23 CXX=clang++-23 setup "$GL7/host" "${COMMON[@]}" -Dgallium-drivers=softpipe,zink -Dvulkan-drivers= \
      -Dzink-static-vk=false -Dbuildtype=debugoptimized
  compile "$GL7/host" src/a7gl/liba7gl.so
  flock "$LOCK" clang-23 -O1 -g -Wall -Wextra -Wno-unused-parameter -I"$HERE" -I"$MESA/include" "$HERE/test/test_quad.c" \
      -o "$GL7/host/test_quad" -L"$GL7/host/src/a7gl" -la7gl -Wl,-rpath,"$GL7/host/src/a7gl"
  say "host: $GL7/host/src/a7gl/liba7gl.so $GL7/host/test_quad"
}

runtest() {
  say "test: softpipe"
  ASOFT7_GL=soft "$GL7/host/test_quad" >"$GL7/test-softpipe.log" 2>&1 && say "softpipe PASS" || say "softpipe FAIL ($?)"
  grep -E '^(driver|FAIL)|checks' "$GL7/test-softpipe.log" || true
  local lvp
  lvp=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json 2>/dev/null | head -1)
  if [ -n "$lvp" ]; then
    say "test: zink on lavapipe"
    ASOFT7_GL=gpu LIBGL_ALWAYS_SOFTWARE=1 VK_DRIVER_FILES=$lvp "$GL7/host/test_quad" >"$GL7/test-zink.log" 2>&1 \
      && say "zink PASS" || say "zink FAIL ($?)"
    grep -E '^(driver|FAIL)|checks|MESA|ZINK' "$GL7/test-zink.log" | head -40 || true
  else
    say "no lavapipe ICD: the zink path is not tested here"
  fi
}

crossfile() {
  local f=$GL7/ios7.cross
  # Compiled as 8.0: clang refuses thread_local below iOS 8 even with -femulated-tls. The link is 7.0, only against
  # what iOS 7.1.2 exports, and archive.py writes 7.0 into the objects.
  local args="['--target=arm64-apple-ios8.0', '-isysroot', '$IOS_SDK', '-femulated-tls', '-fno-stack-check', '-D_DARWIN_C_SOURCE', '-include', '$HERE/compat/a7_compat.h'"
  cat >"$f" <<CROSS
[binaries]
c = '$HERE/tools/a7-clang'
cpp = '$HERE/tools/a7-clang++'
objc = '$HERE/tools/a7-clang'
ar = 'llvm-ar-23'
strip = '$(dirname "$IOS_LD")/strip'
pkg-config = '/usr/bin/false'
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
[built-in options]
c_args = $args]
cpp_args = $args, '-fno-aligned-allocation']
objc_args = $args]
objc_link_args = ['--target=arm64-apple-ios7.0', '$GL7/obj/a7_compat.o']
c_link_args = ['--target=arm64-apple-ios7.0', '$GL7/obj/a7_compat.o']
cpp_link_args = ['--target=arm64-apple-ios7.0', '$GL7/obj/a7_compat.o', '-Wl,-undefined,dynamic_lookup']
CROSS
  echo "$f"
}

ios() {
  mesa
  say "stubs from $CACHE"
  python3 "$HERE/tools/ios7-tbds.py" "$CACHE" "$A7_TBD" >"$GL7/tbds.log"
  mkdir -p "$GL7/obj" "$GL7/out"
  flock "$LOCK" "$HERE/tools/a7-clang" --target=arm64-apple-ios7.0 -isysroot "$IOS_SDK" -O2 -femulated-tls -Wall \
      -c "$HERE/compat/a7_compat.c" -o "$GL7/obj/a7_compat.o"
  flock "$LOCK" "$HERE/tools/a7-clang++" --target=arm64-apple-ios8.0 -isysroot "$IOS_SDK" -O2 -std=c++17 -fvisibility=hidden \
      -c "$HERE/compat/a7_shared_mutex.cpp" -o "$GL7/obj/a7_shared_mutex.o"
  local cross id
  cross=$(crossfile)
  id=$( (git -C "$MESA" rev-parse HEAD; git -C "$MESA" diff HEAD) | sha256sum | cut -c1-40)
  say "iOS 7 configure"
  setup "$GL7/ios" --cross-file "$cross" "${COMMON[@]}" -Dgallium-drivers=softpipe,zink -Dvulkan-drivers=freedreno \
      -Dfreedreno-kmds=darwin -Dtu-darwin-abi-dir="$ADRENO_ABI" -Dtu-builtin-source-id="$id$(echo "$id" | cut -c1-24)" \
      -Dtu-build-id="$id" -Dzink-static-vk=true -Dbuildtype=release -Db_ndebug=true
  say "iOS 7 compile"
  compile "$GL7/ios" src/a7gl/liba7gl.dylib
  link
}

link() {
  say "archive and trial link"
  python3 "$HERE/tools/archive.py" "$GL7/ios" src/a7gl/liba7gl.dylib "$GL7/out/liba7gl.a" "$GL7/obj/a7_compat.o" "$GL7/obj/a7_shared_mutex.o"
  flock "$LOCK" "$HERE/tools/a7-clang++" --target=arm64-apple-ios7.0 -isysroot "$IOS_SDK" -dynamiclib \
      -install_name /usr/lib/liba7gl.dylib -Wl,-force_load,"$GL7/out/liba7gl.a" -Wl,-exported_symbol,'_a7gl_*' \
      -Wl,-dead_strip -framework IOKit -lz -o "$GL7/out/liba7gl.dylib" 2>"$GL7/out/link.log" || {
    cat "$GL7/out/link.log"; return 1; }
  "$(dirname "$IOS_LD")/strip" -x "$GL7/out/liba7gl.dylib" -o "$GL7/out/liba7gl.stripped.dylib"
  python3 "$HERE/tools/check-dylib.py" "$CACHE" "$GL7/out/liba7gl.stripped.dylib" | tee "$GL7/out/check.txt"
  stat -c '%s %n' "$GL7/out/liba7gl.a" "$GL7/out/liba7gl.dylib" "$GL7/out/liba7gl.stripped.dylib"
}

case "${1:-all}" in
  mesa) mesa ;; host) host ;; test) runtest ;; ios) ios ;; link) link ;; all) host; runtest; ios ;;
  *) echo "usage: userland/gl7/build.sh [mesa|host|test|ios|link|all]" >&2; exit 2 ;;
esac
