#!/bin/bash
# Build the Metal plug-in, NativeAdrenoMetal.bundle, for iOS 16.7 (iPhone10,3 20H392, plain arm64, no pointer authentication) on
# Linux, without Xcode.
#
#   userland/metal/ios16/build.sh [stage|turnip|bridge|plugin|finish|addon|all]       (default: all)
#
# The iOS 27 plug-in is built by `oneios-tool build guest metal` (userland/metal/build.sh), the watchOS one by
# userland/metal/watch/build.sh. This script is the same recipe for an iPhone X's iOS 16: the same pinned sources (external/), the
# same patches, the same staged edits (`oneios-tool ios metal-stage-edit --rt`, with userland/metal/hooks/iPhone10,3-20H392.json),
# the same Turnip, metal2vulkan-rt and plug-in scripts, with what a 16.7 image needs different (userland/metal/ios16/stage-ios16.py):
#   - the compiler target arm64-apple-ios16.0 (LC_BUILD_VERSION platform 2, minos 16.0), through IOS_TARGET of scripts/ios/env.sh;
#   - the stubs of the link are the 20H392 shared cache's own (userland/metal/ios16/ios16-stubs.sh), arm64-ios;
#   - no pointer authentication: no PAC renames, no RustPacBoundary, a Mach-O of subtype 0;
#   - the plug-in does not read or write fixed addresses of iPadOS 17.7's QuartzCore (ONEIOS_IOS16);
#   - the Rust bridge is built for aarch64-apple-ios (std from source, so every object of it has minos 16.0);
#   - the checks are `oneios-tool ios macho-check --arch arm64` against the 20H392 stubs.
# Nothing of the iOS 27 or watch recipe is edited: with another target this script refuses to run.
#
# Settings (environment):
#   IOS16_TBD      stubs from the 20H392 cache (ios16-stubs.sh makes them)             default $ROOT/out/ios16-tbd-20H392
#   ONEIOS_METAL_EXT  folder with the pinned sources (Droid-VM-UniXNU NativeMetal NativeAdreno NativeMobileDisplay AdrenoPM4
#                     mesa-droidvm)                                                     default $ROOT/external
#   M2V_SRC        the metal2vulkan-rt tree to build the bridge from (a git tree)       default $ROOT/external/metal2vulkan-rt
#   METAL_WORK, METAL_OUT, ONEIOS_TOOL, JOBS (at most 4), IOS_SDK, IOS_LD, IOS_CLANG, IOS_LINK_SDK (default 26.5), IOS_MIN (16.0)
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
TARGET_ID=${ONEIOS_METAL_TARGET:-iPhone10,3 20H392}
case "$TARGET_ID" in iPhone10,3\ 20H392) ;; *) echo "ios16-metal: target $TARGET_ID is not iPhone10,3 20H392; other targets: userland/metal/build.sh, userland/metal/watch/build.sh" >&2; exit 2 ;; esac
HOOKS=$ROOT/userland/metal/hooks/${TARGET_ID/ /-}.json
[ -f "$HOOKS" ] || { echo "ios16-metal: no $HOOKS" >&2; exit 1; }
WORK=${METAL_WORK:-$ROOT/out/metal-ios16}
R=$WORK/root
EXT=${ONEIOS_METAL_EXT:-$ROOT/external}
OUT=${METAL_OUT:-$ROOT/out/userland-ios16}
export ONEIOS_TOOL=${ONEIOS_TOOL:-$ROOT/tools/oneios-tool/target/release/oneios-tool}
[ -x "$ONEIOS_TOOL" ] || { echo "ios16-metal: no oneios-tool at $ONEIOS_TOOL (ONEIOS_TOOL=...)" >&2; exit 1; }
JOBS=${JOBS:-4}; [ "$JOBS" -le 4 ] || JOBS=4
LOCK=${BUILD_LOCK:-/root/asoft-build.lock}   # one compile at a time on this machine (flock)
export JOBS
IOS16_TBD=${IOS16_TBD:-$ROOT/out/ios16-tbd-20H392}
M2V_SRC=${M2V_SRC:-$ROOT/external/metal2vulkan-rt}
NIGHTLY=${RT_TOOLCHAIN:-nightly-2026-11-03}
RUST_TARGET=aarch64-apple-ios

# ---- the toolchain: scripts/ios/env.sh with an arm64 iOS 16 target and the 20H392 stubs ----
export IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
export IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
TOOLS=${IOS16_TOOLS:-$WORK/tools}
mkdir -p "$TOOLS"
ln -sfn /usr/bin/clang-23 "$TOOLS/clang"; ln -sfn /usr/bin/clang++-23 "$TOOLS/clang++"
for t in llvm-ar llvm-objcopy llvm-as llvm-nm; do ln -sfn "/usr/bin/$t-23" "$TOOLS/$t"; done
export IOS_CLANG=${IOS_CLANG:-$TOOLS/clang}
export IOS_TBD=$IOS16_TBD
export IOS_MIN=${IOS_MIN:-16.0}
export IOS_TARGET=arm64-apple-ios$IOS_MIN
export IOS_LINK_SDK=${IOS_LINK_SDK:-26.5}
export PATH="$ROOT/userland/metal/shim:$TOOLS:${METAL_VENV:-/root/asoft-macos/venv}/bin:/root/.cargo/bin:$PATH"
export CC_aarch64_apple_ios=$ROOT/scripts/ios/ios-clang CXX_aarch64_apple_ios=$ROOT/scripts/ios/ios-clang++
export AR_aarch64_apple_ios=$TOOLS/llvm-ar
export IPHONEOS_DEPLOYMENT_TARGET=$IOS_MIN
# scripts/ios/env.sh exports IOS_DIR, IOS_HOST, IOS_CCTOOLS, IOS_SDK_VERSION, IOS_LD_VERSION ... (the xcrun shim and ios-clang read them)
. "$ROOT/scripts/ios/env.sh" || { echo "ios16-metal: scripts/ios/env.sh failed" >&2; exit 1; }
say() { echo "ios16-metal: $*"; }
die() { echo "ios16-metal: $*" >&2; exit 1; }
[ -f "$IOS_TBD/usr/lib/libSystem.B.tbd" ] || die "no stubs in $IOS_TBD (userland/metal/ios16/ios16-stubs.sh)"
grep -q 'arm64-ios' "$IOS_TBD/usr/lib/libSystem.B.tbd" || die "$IOS_TBD is not made for arm64 iOS (targets arm64-ios)"
! grep -q 'arm64e-ios' "$IOS_TBD/usr/lib/libSystem.B.tbd" || die "$IOS_TBD has arm64e stubs: it is not iOS 16's"

disk() { local f; f=$(df --output=avail -BG "${METAL_DISK:-/mnt/d}" | tail -n 1 | tr -dc '0-9'); [ "${f:-0}" -ge "${METAL_MIN_FREE_GB:-5}" ] || die "only ${f} GB free on ${METAL_DISK:-/mnt/d}, need ${METAL_MIN_FREE_GB:-5}"; }

copytree() { rm -rf "$2"; mkdir -p "$2"; (cd "$1" && tar --exclude=.git -cf - .) | (cd "$2" && tar -xf -); }

MESA_PATCHES="trace-turnip-init.patch turnip-idle-bo-cache.patch turnip-submit-split.patch turnip-clear-unused-sp-xs-bases.patch turnip-a8xx-no-fs-tex-prefetch.patch turnip-a8xx-bindless-invalidate.patch turnip-a830-double-pvtmem.patch turnip-gmem-mutable-swap.patch turnip-darwin-lazy-mappable-and-ro.patch turnip-descriptor-set-align.patch turnip-dynamic-feedback-gmem.patch turnip-a750-sysmem-clear-coherency.patch turnip-a750-sysmem-prim-mode.patch turnip-darwin-device-va-refresh.patch turnip-darwin-live-va-diagnostic.patch"
PLUGIN_INCLUDES="drivers/brightness/BacklightMode.inc userland/metal/DisplayWide.inc userland/metal/ScreenRecord.inc userland/metal/PrewarmSwitches.inc userland/metal/DisplayLinks.inc userland/metal/KeepRoom.inc userland/metal/CompileDeadline.inc userland/metal/SnapshotFormat.inc userland/metal/CommandPoolRow.inc userland/metal/ShaderFix.inc userland/metal/BootRow.inc userland/metal/ShaderCacheRow.inc"

stage() {
  say "stage into $R"
  for d in Droid-VM-UniXNU NativeMetal NativeAdreno NativeMobileDisplay AdrenoPM4 mesa-droidvm; do [ -d "$EXT/$d" ] || die "no $EXT/$d"; done
  mkdir -p "$R/drivers" "$R/kits" "$R/.cache/gpu-reference" "$R/.cache/mesa-venv/bin" "$R/.cache/mesa-tools/bin" "$R/build"
  copytree "$EXT/Droid-VM-UniXNU/scripts" "$R/scripts"
  copytree "$EXT/Droid-VM-UniXNU/patches" "$R/patches"
  mkdir -p "$R/patches/metal2vulkan" "$R/patches/mesa"
  for p in "$ROOT"/userland/metal/patches/metal2vulkan/*.patch; do [ -f "$p" ] && cp "$p" "$R/patches/metal2vulkan/9$(basename "$p")"; done
  for n in trace-metal-vulkan-init.patch m2v-spare-command-pools.patch m2v-idle-memory.patch m2v-compile-deadline.patch; do cp "$ROOT/userland/metal/$n" "$R/patches/metal2vulkan/$n"; done
  cp "$ROOT/userland/metal/trace-metal-surfaces.patch" "$R/patches/trace-metal-surfaces.patch"
  copytree "$EXT/NativeMetal" "$R/drivers/AdrenoMetal"
  copytree "$EXT/NativeAdreno" "$R/drivers/Adreno740"
  copytree "$EXT/NativeMobileDisplay" "$R/drivers/GopFramebuffer"
  copytree "$EXT/AdrenoPM4" "$R/kits/AdrenoPM4"
  ln -sfn "$(command -v meson)" "$R/.cache/mesa-venv/bin/meson"
  # the Mesa patches (the pins' list, then userland/metal's), applied to a clone of the pinned Mesa. iOS 16's QuartzCore exports
  # CAEDRMetadata (objc-classes of its 20H392 stub), so Mesa's WSI keeps its direct reference: no Mesa patch of this target.
  for n in $MESA_PATCHES; do cp "$ROOT/userland/metal/$n" "$R/patches/mesa/$n"; done
  if [ ! -d "$R/.cache/mesa-work/.git" ]; then
    git clone -q "$EXT/mesa-droidvm" "$R/.cache/mesa-work"
    python3 - "$R" "$MESA_PATCHES" <<'PY'
import json, subprocess, sys
root, mine = sys.argv[1], sys.argv[2].split()
pins = json.load(open(root + '/scripts/data/adreno-compiler-inputs.json'))
patches = [root + '/' + p for p in pins['patches']] + [root + '/patches/mesa/' + n for n in mine]
seen = []
for p in patches:
    if p not in seen:
        seen.append(p)
for p in seen:
    subprocess.run(['git', '-C', root + '/.cache/mesa-work', 'apply', p], check=True)
print('ios16-metal: Mesa %s with %d patches' % (subprocess.check_output(['git', '-C', root + '/.cache/mesa-work', 'rev-parse', '--short', 'HEAD'], text=True).strip(), len(seen)))
PY
  fi
  # metal2vulkan's own work tree is the legacy bridge's; the rt bridge does not read it
  [ -d "$R/.cache/gpu-reference/metal2vulkan/.git" ] || { mkdir -p "$R/.cache/gpu-reference/metal2vulkan"; git -C "$R/.cache/gpu-reference/metal2vulkan" init -q; }
  local knows=0
  if echo 'int x;' | "$ROOT/scripts/ios/ios-clang" -Werror -Wno-error=unused-but-set-global -x c -c - -o /dev/null 2>/dev/null; then knows=1; fi
  "$ONEIOS_TOOL" ios metal-stage-edit --rt "$R" "$HOOKS" "$JOBS" "$knows"
  for f in $PLUGIN_INCLUDES; do cat "$ROOT/$f" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"; say "staged $f"; done
  cat "$ROOT/userland/metal/rt/RtSwitches.inc" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"; say "staged userland/metal/rt/RtSwitches.inc"
  # what an iOS 16 build needs different in the staged scripts and sources
  python3 "$HERE/stage-ios16.py" "$R"
}

turnip() {
  disk; say "Turnip (-j$JOBS) for $IOS_TARGET"
  [ -d "$R/build" ] || die "stage first"
  ( cd "$R" && flock "$LOCK" python3 scripts/build-turnip-darwin.py --target ios27 )
}

bridge() {
  disk; say "metal2vulkan-rt bridge for $RUST_TARGET ($IOS_TARGET) from $M2V_SRC"
  [ -d "$M2V_SRC/.git" ] || [ -f "$M2V_SRC/.git" ] || die "no metal2vulkan-rt tree at $M2V_SRC"
  local W=${M2V_RT_WORK:-$WORK/m2v-rt} B
  B=$W/bridge; mkdir -p "$B" "$R/build/adreno-metal-bridge/ios27"
  llvm-as -o "$B/runtime_examples.air" "$M2V_SRC/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll"
  llvm-as -o "$B/function_constant.air" "$M2V_SRC/crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll"
  llvm-as -o "$B/scanout_convert.air" "$EXT/NativeMetal/shaders/scanout_convert.ll"
  cp "$M2V_SRC/rust-toolchain.toml" "$B/rust-toolchain.toml"
  local RTID; RTID=$( (git -C "$M2V_SRC" rev-parse HEAD; git -C "$M2V_SRC" diff HEAD) | sha256sum | cut -c1-32)
  cat > "$B/Cargo.toml" <<TOML
[package]
name = "adreno-metal-bridge-rt"
version = "0.2.0"
edition = "2021"
[workspace]
[lib]
name = "adreno_metal_bridge_rt"
path = "$ROOT/userland/metal/rt/bridge/src/lib.rs"
crate-type = ["rlib", "staticlib"]
[[bin]]
name = "m2v-rt-check"
path = "$ROOT/userland/metal/rt/bridge/src/bin/m2v-rt-check.rs"
[dependencies]
metal2vulkan-runtime = { path = "$M2V_SRC/crates/metal2vulkan-runtime" }
metal2vulkan = { path = "$M2V_SRC/crates/metal2vulkan", features = ["ash"] }
ash = { version = "0.38", default-features = false, features = ["std"] }
libc = "0.2"
[profile.release]
panic = "unwind"
debug = 1
lto = "fat"
codegen-units = 1
TOML
  [ -f "$B/Cargo.lock" ] || cp /root/wt/m2v27-build/m2v-rt-new/bridge/Cargo.lock "$B/Cargo.lock" 2>/dev/null || true
  ( cd "$B" && CARGO_TARGET_DIR="$W/target" RUSTC_BOOTSTRAP=1 NMB_FIXTURE_AIR="$B/runtime_examples.air" NMB_FC_AIR="$B/function_constant.air" \
      NMB_SCANOUT_AIR="$B/scanout_convert.air" NMB_RUNTIME_ID="$RTID" CARGO_BUILD_JOBS=$JOBS SDKROOT=$IOS_SDK \
      CARGO_TARGET_AARCH64_APPLE_IOS_LINKER=$ROOT/scripts/ios/ios-clang \
      flock "$LOCK" cargo +"$NIGHTLY" build --release --lib -Z build-std=std,panic_unwind --target $RUST_TARGET --jobs "$JOBS" )
  cp "$W/target/$RUST_TARGET/release/libadreno_metal_bridge_rt.a" "$R/build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a"
  echo "$RTID $(git -C "$M2V_SRC" rev-parse HEAD)" > "$W/rt-id.txt"
  say "bridge $(stat -c %s "$R/build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a") bytes, runtime id $RTID"
}

plugin() {
  disk; say "plug-in"
  local id=$R/build/mesa-tu-ios27/oneios-tu-build-id.txt
  [ -f "$id" ] && printf '#define ONEIOS_TURNIP_BUILD "%s"\n' "$(tr -d '[:space:]' < "$id")" > "$R/drivers/AdrenoMetal/OneiOSTurnipBuild.h"
  ( cd "$R" && flock "$LOCK" python3 scripts/build-adreno-metal-plugin.py --target ios27 )
}

finish() {
  say "finish: $OUT"
  local built=$R/build/adreno-metal-plugin27/NativeAdrenoMetal.bundle B=$OUT/NativeAdrenoMetal.bundle
  [ -f "$built/NativeAdrenoMetal" ] && [ -f "$built/libvulkan_freedreno.dylib" ] || die "no built bundle in $built"
  mkdir -p "$OUT"; rm -rf "$B"; cp -a "$built" "$B"
  echo "$TARGET_ID" > "$B/oneios-target"
  # arm64 (not arm64e), platform iOS, 4 KiB signature pages, every import bound to a library of the 20H392 stubs
  "$ONEIOS_TOOL" ios macho-check --arch arm64 --tbd "$IOS16_TBD" --local "$B/libvulkan_freedreno.dylib" \
    "$B/NativeAdrenoMetal" "$B/libvulkan_freedreno.dylib" | tee "$OUT/NativeAdrenoMetal.check.txt"
  "$ONEIOS_TOOL" ios metal-record "$ROOT" "$B" "$OUT/NativeAdrenoMetal.build.json" "$HOOKS" "$TARGET_ID" \
    || say "metal-record refused (the build record is the iOS 27 recipe's); sha256 list below instead"
  ( cd "$OUT" && sha256sum NativeAdrenoMetal.bundle/NativeAdrenoMetal NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib \
      > NativeAdrenoMetal.sha256 && stat -c '%s %n' NativeAdrenoMetal.bundle/NativeAdrenoMetal NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib >> NativeAdrenoMetal.sha256 )
  echo rt > "$OUT/NativeAdrenoMetal.runtime"
}

addon() {
  say "addon"
  "$ONEIOS_TOOL" ios gpuaddon "$OUT/NativeAdrenoMetal.bundle" "$OUT/NativeAdrenoMetal.gpuaddon"
  sha256sum "$OUT/NativeAdrenoMetal.gpuaddon" | tee -a "$OUT/NativeAdrenoMetal.sha256"
  : > "$OUT/NativeAdrenoMetal.gpuaddon.cdhashes"
  for f in NativeAdrenoMetal libvulkan_freedreno.dylib; do
    echo "$(codesign --display --verbose=4 "$OUT/NativeAdrenoMetal.bundle/$f" 2>&1 | sed -n 's/^CDHash=//p') NativeAdrenoMetal.bundle/$f" >> "$OUT/NativeAdrenoMetal.gpuaddon.cdhashes"
  done
}

case "${1:-all}" in
  stage) stage ;; turnip) turnip ;; bridge) bridge ;; plugin) plugin ;; finish) finish ;; addon) addon ;;
  all) stage; turnip; bridge; plugin; finish; addon ;;
  *) echo "usage: userland/metal/ios16/build.sh [stage|turnip|bridge|plugin|finish|addon|all]" >&2; exit 2 ;;
esac
say "step ${1:-all} done"
