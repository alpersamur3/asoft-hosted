#!/bin/bash
# Build the Metal plug-in, NativeAdrenoMetal.bundle, for visionOS (RealityDevice14,1 24N120, arm64e) on Linux, without Xcode.
#
#   userland/metal/vision/build.sh [stage|turnip|bridge|plugin|finish|addon|all]       (default: all)
#
# The watchOS recipe (userland/metal/watch/build.sh) ported to visionOS 27.2: the same pinned sources (external/), the same
# patches, the same staged edits (`oneios-tool ios metal-stage-edit`, with userland/metal/hooks/RealityDevice14,1-24N120.json),
# the same Turnip, metal2vulkan-rt and plug-in scripts. What a visionOS image needs different:
#   - the compiler target arm64e-apple-xros27.0 (LC_BUILD_VERSION platform 11), through IOS_TARGET of scripts/ios/env.sh;
#   - the stubs of the link are the visionOS cache's own (userland/metal/vision/xros-stubs.sh), targets arm64e-xros;
#   - the staged build scripts read the triple from IOS_TARGET (userland/metal/vision/stage-vision.py);
#   - the Mesa patches 0002 and 0003 of the watch recipe; not 0001: visionOS's QuartzCore has CAMetalLayer and CAEDRMetadata,
#     so the Vulkan WSI's Metal layer compiles and links as on iOS (no stub of it);
#   - the Rust bridge is built for the target spec userland/metal/vision/arm64e-apple-xros.json (arm64e-apple-ios with os
#     visionos, llvm target arm64e-apple-xros), std from source, so every object of it is platform 11;
#   - the checks are userland/metal/vision/macho-check.py --platform xros (the Rust macho-check knows platform 2 only).
# Nothing of the iOS or watch recipe is edited: with another target this script refuses to run, and oneios-tool is used as it is.
#
# Settings (environment):
#   XROS_TBD       stubs from the visionOS cache (xros-stubs.sh makes them)             default $ROOT/out/xros-tbd
#   ONEIOS_METAL_EXT  folder with the pinned sources (Droid-VM-UniXNU NativeMetal NativeAdreno NativeMobileDisplay AdrenoPM4
#                     mesa-droidvm metal2vulkan)                                        default $ROOT/external
#   M2V_SRC        the metal2vulkan-rt tree to build the bridge from (a git tree)       default $ROOT/external/metal2vulkan-rt
#   METAL_WORK, METAL_OUT, ONEIOS_TOOL, JOBS (at most 4), IOS_SDK, IOS_LD, IOS_CLANG, IOS_LINK_SDK (default 26.5), IOS_MIN (27.0)
#   METAL_DISK     the folder whose disk is checked for free space before a compile     default $WORK; METAL_MIN_FREE_MB (500)
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
TARGET_ID=${ONEIOS_METAL_TARGET:-RealityDevice14,1 24N120}
case "$TARGET_ID" in "RealityDevice14,1 24N120") ;; *) echo "vision-metal: target $TARGET_ID is not RealityDevice14,1 24N120; iPhone targets: userland/metal/build.sh, watch: userland/metal/watch/build.sh" >&2; exit 2 ;; esac
HOOKS=$ROOT/userland/metal/hooks/${TARGET_ID/ /-}.json
[ -f "$HOOKS" ] || { echo "vision-metal: no $HOOKS" >&2; exit 1; }
WORK=${METAL_WORK:-$ROOT/out/metal-vision}
R=$WORK/root
EXT=${ONEIOS_METAL_EXT:-$ROOT/external}
OUT=${METAL_OUT:-$ROOT/out/userland-vision}
export ONEIOS_TOOL=${ONEIOS_TOOL:-$ROOT/tools/oneios-tool/target/release/oneios-tool}
[ -x "$ONEIOS_TOOL" ] || { echo "vision-metal: no oneios-tool at $ONEIOS_TOOL (ONEIOS_TOOL=...)" >&2; exit 1; }
JOBS=${JOBS:-4}; [ "$JOBS" -le 4 ] || JOBS=4
LOCK=${BUILD_LOCK:-/root/asoft-build.lock}   # one compile at a time on this machine (flock)
export JOBS
XROS_TBD=${XROS_TBD:-$ROOT/out/xros-tbd}
M2V_SRC=${M2V_SRC:-$ROOT/external/metal2vulkan-rt}
NIGHTLY=${RT_TOOLCHAIN:-nightly-2026-11-03}

# ---- the toolchain: scripts/ios/env.sh with a visionOS target and the visionOS cache's stubs ----
export IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
# ld64-956.6 does not know the platform name xros (-platform_version xros ...): userland/metal/vision/xros-ld, as `ld` of a folder of
# links to the real cctools (IOS_CCTOOLS is the folder of IOS_LD), turns it into the number 11.
export XROS_REAL_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
XCT=$WORK/xros-cctools
mkdir -p "$XCT"
for f in "$(dirname "$XROS_REAL_LD")"/*; do ln -sfn "$f" "$XCT/$(basename "$f")"; done
rm -f "$XCT/ld"; cp "$HERE/xros-ld" "$XCT/ld"; chmod +x "$XCT/ld"
export IOS_LD=$XCT/ld
TOOLS=${VISION_TOOLS:-$WORK/tools}
mkdir -p "$TOOLS"
ln -sfn /usr/bin/clang-23 "$TOOLS/clang"; ln -sfn /usr/bin/clang++-23 "$TOOLS/clang++"
for t in llvm-ar llvm-objcopy llvm-as llvm-nm; do ln -sfn "/usr/bin/$t-23" "$TOOLS/$t"; done
# The macOS SDK's headers name ios and not visionos in their availability annotations, which clang marks "unavailable on visionOS"
# for an xros target: userland/metal/vision/xros-compat.h (put in front of every compile by these two wrappers) reads them as
# visionOS's. clang++ is "${IOS_CLANG}++" for scripts/ios/ios-clang++.
for pair in "xros-clang:clang-23" "xros-clang++:clang++-23"; do
  printf '#!/bin/sh\nexec /usr/bin/%s -include "%s" -Wno-unguarded-availability-new -D_LIBCPP_DISABLE_AVAILABILITY "$@"\n' "${pair#*:}" "$HERE/xros-compat.h" > "$TOOLS/${pair%%:*}"
  chmod +x "$TOOLS/${pair%%:*}"
done
export IOS_CLANG=${IOS_CLANG:-$TOOLS/xros-clang}
export IOS_TBD=$XROS_TBD
export IOS_MIN=${IOS_MIN:-27.0}
export IOS_TARGET=arm64e-apple-xros$IOS_MIN
export IOS_LINK_SDK=${IOS_LINK_SDK:-26.5}
export PATH="$ROOT/userland/metal/shim:$TOOLS:${METAL_VENV:-/root/asoft-macos/venv}/bin:/root/.cargo/bin:$PATH"
export CC_arm64e_apple_xros=$ROOT/scripts/ios/ios-clang CXX_arm64e_apple_xros=$ROOT/scripts/ios/ios-clang++
export AR_arm64e_apple_xros=$TOOLS/llvm-ar
export XROS_DEPLOYMENT_TARGET=$IOS_MIN
# scripts/ios/env.sh exports IOS_DIR, IOS_HOST, IOS_CCTOOLS, IOS_SDK_VERSION, IOS_LD_VERSION ... (the xcrun shim and ios-clang read them)
. "$ROOT/scripts/ios/env.sh" || { echo "vision-metal: scripts/ios/env.sh failed" >&2; exit 1; }
say() { echo "vision-metal: $*"; }
die() { echo "vision-metal: $*" >&2; exit 1; }
[ -f "$IOS_TBD/usr/lib/libSystem.B.tbd" ] || die "no stubs in $IOS_TBD (userland/metal/vision/xros-stubs.sh)"
grep -q 'arm64e-xros' "$IOS_TBD/usr/lib/libSystem.B.tbd" || die "$IOS_TBD is not made for visionOS (targets arm64e-xros)"
grep -qi "$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["cache_uuid"])' "$HOOKS")" "$IOS_TBD/tbd.json" || die "$IOS_TBD is not made from the cache of $HOOKS (cache_uuid)"

disk() { local f; mkdir -p "${METAL_DISK:-$WORK}"; f=$(df --output=avail -BM "${METAL_DISK:-$WORK}" | tail -n 1 | tr -dc '0-9'); [ "${f:-0}" -ge "${METAL_MIN_FREE_MB:-500}" ] || die "only ${f} MB free on ${METAL_DISK:-$WORK}, need ${METAL_MIN_FREE_MB:-500}"; }

copytree() { rm -rf "$2"; mkdir -p "$2"; (cd "$1" && tar --exclude=.git -cf - .) | (cd "$2" && tar -xf -); }

MESA_PATCHES="trace-turnip-init.patch turnip-idle-bo-cache.patch turnip-submit-split.patch turnip-clear-unused-sp-xs-bases.patch turnip-a8xx-no-fs-tex-prefetch.patch turnip-a8xx-bindless-invalidate.patch turnip-a830-double-pvtmem.patch turnip-gmem-mutable-swap.patch turnip-darwin-lazy-mappable-and-ro.patch turnip-descriptor-set-align.patch turnip-dynamic-feedback-gmem.patch turnip-a750-sysmem-clear-coherency.patch turnip-a750-sysmem-prim-mode.patch turnip-darwin-device-va-refresh.patch turnip-darwin-live-va-diagnostic.patch"
PLUGIN_INCLUDES="drivers/brightness/BacklightMode.inc userland/metal/DisplayWide.inc userland/metal/ScreenRecord.inc userland/metal/PrewarmSwitches.inc userland/metal/DisplayLinks.inc userland/metal/KeepRoom.inc userland/metal/CompileDeadline.inc userland/metal/SnapshotFormat.inc userland/metal/CommandPoolRow.inc userland/metal/ShaderFix.inc"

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
  # the Mesa patches (the pins' list, then userland/metal's), applied to a clone of the pinned Mesa
  for n in $MESA_PATCHES; do cp "$ROOT/userland/metal/$n" "$R/patches/mesa/$n"; done
  if [ ! -d "$R/.cache/mesa-work/.git" ]; then
    git clone -q --shared "$EXT/mesa-droidvm" "$R/.cache/mesa-work"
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
print('vision-metal: Mesa %s with %d patches' % (subprocess.check_output(['git', '-C', root + '/.cache/mesa-work', 'rev-parse', '--short', 'HEAD'], text=True).strip(), len(seen)))
PY
  fi
  # the plug-in's Mesa patches that only this target needs
  for p in "$HERE"/mesa-patches/*.patch; do
    [ -f "$p" ] || continue
    n=$(basename "$p")
    if ! git -C "$R/.cache/mesa-work" apply --check -R "$p" >/dev/null 2>&1; then
      git -C "$R/.cache/mesa-work" apply "$p" || die "git apply $n"; say "Mesa patch $n applied"
    else say "Mesa patch $n already applied"; fi
  done
  # metal2vulkan's own work tree is the legacy bridge's; the rt bridge does not read it
  [ -d "$R/.cache/gpu-reference/metal2vulkan/.git" ] || { mkdir -p "$R/.cache/gpu-reference/metal2vulkan"; git -C "$R/.cache/gpu-reference/metal2vulkan" init -q; }
  local knows=0
  if echo 'int x;' | "$ROOT/scripts/ios/ios-clang" -Werror -Wno-error=unused-but-set-global -x c -c - -o /dev/null 2>/dev/null; then knows=1; fi
  "$ONEIOS_TOOL" ios metal-stage-edit --rt "$R" "$HOOKS" "$JOBS" "$knows"
  for f in $PLUGIN_INCLUDES; do cat "$ROOT/$f" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"; say "staged $f"; done
  # the includes this tree has beyond the list above (the boot timing rows, the persistent shader cache's rows)
  for f in userland/metal/BootRow.inc userland/metal/ShaderCacheRow.inc; do
    [ -f "$ROOT/$f" ] && { cat "$ROOT/$f" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"; say "staged $f"; }
  done
  cat "$HERE/VisionVirtgpu.inc" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"; say "staged userland/metal/vision/VisionVirtgpu.inc"
  cat "$ROOT/userland/metal/rt/RtSwitches.inc" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm"; say "staged userland/metal/rt/RtSwitches.inc"
  # what visionOS needs different in the staged scripts
  python3 "$HERE/stage-vision.py" "$R" "$HERE/mesa-patches" "$ROOT"
}

turnip() {
  disk; say "Turnip (-j$JOBS)"
  [ -d "$R/build" ] || die "stage first"
  ( cd "$R" && flock "$LOCK" python3 scripts/build-turnip-darwin.py --target ios27 )
}

bridge() {
  disk; say "metal2vulkan-rt bridge for $IOS_TARGET from $M2V_SRC"
  [ -d "$M2V_SRC/.git" ] || [ -f "$M2V_SRC/.git" ] || die "no metal2vulkan-rt tree at $M2V_SRC"
  local W=${M2V_RT_WORK:-$WORK/m2v-rt} B
  B=$W/bridge; mkdir -p "$B" "$R/build/adreno-metal-bridge/ios27"
  llvm-as -o "$B/runtime_examples.air" "$M2V_SRC/crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll"
  llvm-as -o "$B/function_constant.air" "$M2V_SRC/crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll"
  llvm-as -o "$B/scanout_convert.air" "$EXT/NativeMetal/shaders/scanout_convert.ll"
  cp "$M2V_SRC/rust-toolchain.toml" "$B/rust-toolchain.toml"
  cp "$HERE/arm64e-apple-xros.json" "$B/arm64e-apple-xros.json"
  local RTID; RTID=$( (git -C "$M2V_SRC" rev-parse HEAD; git -C "$M2V_SRC" diff HEAD; cat "$ROOT"/userland/metal/rt/bridge/src/abi/*.rs) | sha256sum | cut -c1-32)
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
      CARGO_TARGET_ARM64E_APPLE_XROS_LINKER=$ROOT/scripts/ios/ios-clang \
      flock "$LOCK" cargo +"$NIGHTLY" build --release --lib -Z build-std=std,panic_unwind -Z json-target-spec --target arm64e-apple-xros.json --jobs "$JOBS" )
  cp "$W/target/arm64e-apple-xros/release/libadreno_metal_bridge_rt.a" "$R/build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a"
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
  python3 "$HERE/macho-check.py" --platform xros --tbd "$XROS_TBD" --local "$B/libvulkan_freedreno.dylib" \
    "$B/NativeAdrenoMetal" "$B/libvulkan_freedreno.dylib" | tee "$OUT/NativeAdrenoMetal.check.txt"
  python3 "$HERE/record.py" "$ROOT" "$R" "$B" "$OUT" "$HOOKS" "$TARGET_ID" "$EXT" "$M2V_SRC" "${M2V_RT_WORK:-$WORK/m2v-rt}"
  echo rt > "$OUT/NativeAdrenoMetal.runtime"
}

addon() {
  say "addon"
  "$ONEIOS_TOOL" ios gpuaddon "$OUT/NativeAdrenoMetal.bundle" "$OUT/NativeAdrenoMetal.gpuaddon"
  # the CDHash list of the addon's Mach-O files, in the iOS list's form (owner-trust.json of the image takes it)
  python3 - "$OUT" > "$OUT/NativeAdrenoMetal.gpuaddon.cdhashes" <<'PY'
import json, sys
r = json.load(open(sys.argv[1] + '/NativeAdrenoMetal.build.json'))
for name, f in r['files'].items():
    print(f['cdhash'], 'addons/NativeAdrenoMetal.bundle/' + name)
PY
}

case "${1:-all}" in
  stage) stage ;; turnip) turnip ;; bridge) bridge ;; plugin) plugin ;; finish) finish ;; addon) addon ;;
  all) stage; turnip; bridge; plugin; finish; addon ;;
  *) echo "usage: userland/metal/vision/build.sh [stage|turnip|bridge|plugin|finish|addon|all]" >&2; exit 2 ;;
esac
say "step ${1:-all} done"
