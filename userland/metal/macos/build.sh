#!/bin/bash
# Build the Metal plug-in, NativeAdrenoMetal.bundle, for macOS 27.2.1 (26B131, arm64e) on Linux, without Xcode.
#
#   userland/metal/macos/build.sh [stage|turnip|bridge|plugin|finish|addon|all]       (default: all but addon)
#
# The iOS 27 plug-in is built by `oneios-tool build guest metal` (userland/metal/build.sh). This script is the same recipe
# for the Mac: the same pinned sources (external/), the same Mesa and frontend patches, the same staged edits
# (`oneios-tool ios metal-stage-edit --rt`), the same Turnip, the bridge on metal2vulkan-rt, with what macOS needs different:
#   - the compiler target arm64e-apple-macos27.0 (LC_BUILD_VERSION platform 1), through IOS_TARGET of scripts/ios/env.sh;
#     the SDK is the MacOSX27.2.sdk of Apple's Command Line Tools, the stubs of the link are the Mac's own shared cache's;
#   - the plug-in class is macOS-DroidVM's overlay/metal/NativeAdrenoMetalPlugin.mm (IOGPU's +[IOGPUMetalDevice
#     registerAcceleratorService:] loads /Library/GPUBundles/<MetalPluginName>.bundle and takes NativeAdrenoMetalDevice),
#     not NativeMetal's iOS class with its QuartzCore hooks: no shared cache address is patched on macOS. The stage edit
#     still wants a hooks file for the iOS class it edits; it gets iPhone18,2-24A446.json, and the edited iOS class is then
#     not compiled. The OneiOS files appended to the iOS class (DisplayWide.inc ... RtSwitches.inc) are not staged; the
#     macOS class gets MacRtSwitches.inc, the part of RtSwitches.inc that applies to a Mac;
#   - the frontend's two own connections open AGXAccelerator (the iOS class is IOAcceleratorES);
#   - two Mesa patches of the Mac (mesa-patches/): Turnip's virtio-gpu backend takes the accelerator's class from
#     TU_DARWIN_SERVICE, and the spiller's next-use distances are sparse sets;
#   - the Rust bridge is built for arm64e-apple-darwin (deployment target 27.0), std from source;
#   - the checks are userland/metal/macos/macho-check.py --platform macos (the Rust macho-check knows platform 2 only).
# Nothing of the iOS recipe is edited, and oneios-tool is used as it is.
#
# Settings (environment):
#   MACOS_TBD      stubs from the Mac's cache                                           default $ROOT/out/macos27-tbd
#   ONEIOS_METAL_EXT  folder with the pinned sources (Droid-VM-UniXNU NativeMetal NativeAdreno NativeMobileDisplay AdrenoPM4
#                     mesa-droidvm)                                                     default $ROOT/external
#   MACOS_DROIDVM  macOS-DroidVM's tree (the plug-in class)                             default $EXT/macOS-DroidVM
#   M2V_SRC        the metal2vulkan-rt tree to build the bridge from (a git tree)       default $ROOT/external/metal2vulkan-rt
#   MACOS_ADDON, MACOS_TRUST  the add-on and trust list in use (`addon` repacks them)   no default
#   METAL_WORK, METAL_OUT, ONEIOS_TOOL, JOBS (at most 8; the Rust build at most 4), IOS_SDK, IOS_LD, IOS_CLANG, IOS_MIN (27.0)
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
TARGET_ID=${ONEIOS_METAL_TARGET:-macOS 26B131}
case "$TARGET_ID" in macOS\ *) ;; *) echo "macos-metal: target $TARGET_ID is not a Mac; iPhone targets: userland/metal/build.sh" >&2; exit 2 ;; esac
HOOKS=$ROOT/userland/metal/hooks/iPhone18,2-24A446.json   # for the iOS class the stage edit patches; not compiled here
[ -f "$HOOKS" ] || { echo "macos-metal: no $HOOKS" >&2; exit 1; }
WORK=${METAL_WORK:-$ROOT/out/metal-macos}
R=$WORK/root
EXT=${ONEIOS_METAL_EXT:-$ROOT/external}
MACOS_DROIDVM=${MACOS_DROIDVM:-$EXT/macOS-DroidVM}
OUT=${METAL_OUT:-$ROOT/out/userland-macos}
export ONEIOS_TOOL=${ONEIOS_TOOL:-$ROOT/tools/oneios-tool/target/release/oneios-tool}
[ -x "$ONEIOS_TOOL" ] || { echo "macos-metal: no oneios-tool at $ONEIOS_TOOL (ONEIOS_TOOL=...)" >&2; exit 1; }
JOBS=${JOBS:-6}; [ "$JOBS" -le 8 ] || JOBS=8
RUST_JOBS=$JOBS; [ "$RUST_JOBS" -le 4 ] || RUST_JOBS=4
LOCK=${BUILD_LOCK:-/root/asoft-build.lock}   # one compile at a time on this machine (flock); another file when the caller holds this one
export JOBS
MACOS_TBD=${MACOS_TBD:-$ROOT/out/macos27-tbd}
M2V_SRC=${M2V_SRC:-$ROOT/external/metal2vulkan-rt}
NIGHTLY=${RT_TOOLCHAIN:-nightly-2026-11-03}

# ---- the toolchain: scripts/ios/env.sh with a macOS target and the Mac's stubs ----
export IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
export IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
TOOLS=${MACOS_TOOLS:-$WORK/tools}
mkdir -p "$TOOLS"
ln -sfn /usr/bin/clang-23 "$TOOLS/clang"; ln -sfn /usr/bin/clang++-23 "$TOOLS/clang++"
for t in llvm-ar llvm-objcopy llvm-as llvm-nm; do ln -sfn "/usr/bin/$t-23" "$TOOLS/$t"; done
export IOS_CLANG=${IOS_CLANG:-$TOOLS/clang}
export IOS_TBD=$MACOS_TBD
export IOS_MIN=${IOS_MIN:-27.0}
export IOS_TARGET=arm64e-apple-macos$IOS_MIN
export PATH="$ROOT/userland/metal/shim:$TOOLS:${METAL_VENV:-/root/asoft-macos/venv}/bin:/root/.cargo/bin:$PATH"
export CC_arm64e_apple_darwin=$ROOT/scripts/ios/ios-clang CXX_arm64e_apple_darwin=$ROOT/scripts/ios/ios-clang++
export AR_arm64e_apple_darwin=$TOOLS/llvm-ar
export MACOSX_DEPLOYMENT_TARGET=$IOS_MIN
# scripts/ios/env.sh exports IOS_DIR, IOS_HOST, IOS_CCTOOLS, IOS_SDK_VERSION, IOS_LD_VERSION ... (the xcrun shim and ios-clang read them)
. "$ROOT/scripts/ios/env.sh" || { echo "macos-metal: scripts/ios/env.sh failed" >&2; exit 1; }
say() { echo "macos-metal: $*"; }
die() { echo "macos-metal: $*" >&2; exit 1; }
[ -f "$IOS_TBD/usr/lib/libSystem.B.tbd" ] || die "no stubs in $IOS_TBD (MACOS_TBD=...)"
grep -q 'arm64e-macos' "$IOS_TBD/usr/lib/libSystem.B.tbd" || die "$IOS_TBD is not made for macOS (targets arm64e-macos)"

disk() { local f; f=$(df --output=avail -BG "${METAL_DISK:-/mnt/d}" | tail -n 1 | tr -dc '0-9'); [ "${f:-0}" -ge "${METAL_MIN_FREE_GB:-3}" ] || die "only ${f} GB free on ${METAL_DISK:-/mnt/d}, need ${METAL_MIN_FREE_GB:-3}"; }

copytree() { rm -rf "$2"; mkdir -p "$2"; (cd "$1" && tar --exclude=.git -cf - .) | (cd "$2" && tar -xf -); }

# The Mesa patches of userland/metal, as userland/metal/build.sh's list (the stage edit records the same names in the pins).
MESA_PATCHES="trace-turnip-init.patch turnip-idle-bo-cache.patch turnip-submit-split.patch turnip-clear-unused-sp-xs-bases.patch turnip-a8xx-no-fs-tex-prefetch.patch turnip-a8xx-bindless-invalidate.patch turnip-a830-double-pvtmem.patch turnip-gmem-mutable-swap.patch turnip-darwin-lazy-mappable-and-ro.patch turnip-descriptor-set-align.patch turnip-dynamic-feedback-gmem.patch turnip-a750-sysmem-clear-coherency.patch turnip-a750-sysmem-prim-mode.patch turnip-darwin-device-va-refresh.patch turnip-darwin-live-va-diagnostic.patch"

stage() {
  say "stage into $R"
  for d in Droid-VM-UniXNU NativeMetal NativeAdreno NativeMobileDisplay AdrenoPM4 mesa-droidvm; do [ -d "$EXT/$d" ] || die "no $EXT/$d"; done
  local class=$MACOS_DROIDVM/overlay/metal/NativeAdrenoMetalPlugin.mm
  [ -f "$class" ] || die "no $class (MACOS_DROIDVM=...)"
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
print('macos-metal: Mesa %s with %d patches' % (subprocess.check_output(['git', '-C', root + '/.cache/mesa-work', 'rev-parse', '--short', 'HEAD'], text=True).strip(), len(seen)))
PY
  fi
  # the Mesa patches that only the Mac needs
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
  # what the Mac needs different in the staged copy
  python3 "$HERE/stage-macos.py" "$R" "$HERE/mesa-patches" "$class"
  # the rt switches of the Mac (iOS's RtSwitches.inc is appended to the iOS class, which is not compiled here)
  cat "$HERE/MacRtSwitches.inc" >> "$R/drivers/AdrenoMetal/NativeAdrenoMetalPluginMacOS.mm"; say "staged userland/metal/macos/MacRtSwitches.inc"
}

turnip() {
  disk; say "Turnip (-j$JOBS)"
  [ -d "$R/build" ] || die "stage first"
  ( cd "$R" && flock "$LOCK" python3 scripts/build-turnip-darwin.py --target ios27 )
}

bridge() {
  disk; say "metal2vulkan-rt bridge for arm64e-apple-darwin ($IOS_TARGET) from $M2V_SRC"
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
  # the dependency versions of the iOS 27 bridge (RT_LOCK: a Cargo.lock of a build of the same rt tree)
  [ -f "$B/Cargo.lock" ] || { [ -n "${RT_LOCK:-}" ] && cp "$RT_LOCK" "$B/Cargo.lock"; } || true
  ( cd "$B" && CARGO_TARGET_DIR="$W/target" RUSTC_BOOTSTRAP=1 NMB_FIXTURE_AIR="$B/runtime_examples.air" NMB_FC_AIR="$B/function_constant.air" \
      NMB_SCANOUT_AIR="$B/scanout_convert.air" NMB_RUNTIME_ID="$RTID" CARGO_BUILD_JOBS=$RUST_JOBS SDKROOT=$IOS_SDK \
      CARGO_TARGET_ARM64E_APPLE_DARWIN_LINKER=$ROOT/scripts/ios/ios-clang \
      flock "$LOCK" cargo +"$NIGHTLY" build --release --lib -Z build-std=std,panic_unwind --target arm64e-apple-darwin --jobs "$RUST_JOBS" )
  cp "$W/target/arm64e-apple-darwin/release/libadreno_metal_bridge_rt.a" "$R/build/adreno-metal-bridge/ios27/libadreno_metal_bridge.a"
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
  python3 "$HERE/macho-check.py" --platform macos --tbd "$MACOS_TBD" --local "$B/libvulkan_freedreno.dylib" \
    "$B/NativeAdrenoMetal" "$B/libvulkan_freedreno.dylib" | tee "$OUT/NativeAdrenoMetal.check.txt"
  python3 "$HERE/record.py" "$ROOT" "$R" "$B" "$OUT" "$TARGET_ID" "$EXT" "$MACOS_DROIDVM" "$M2V_SRC" "${M2V_RT_WORK:-$WORK/m2v-rt}"
  echo rt > "$OUT/NativeAdrenoMetal.runtime"
}

# The Mac's add-on (NGPUADD2, kernel.kc.gpuaddon) holds the bundle as /Library/GPUBundles wants it (Contents/MacOS) next to
# files this build does not make (the boot shim, unixnu-absentd): the add-on in use is repacked with the new bundle, and the
# trust list in use gets the new CDHashes in place of the old bundle's.
addon() {
  say "addon"
  [ -f "${MACOS_ADDON:-}" ] && [ -f "${MACOS_TRUST:-}" ] || die "MACOS_ADDON and MACOS_TRUST: the add-on and owner-trust.json in use"
  python3 "$HERE/addon.py" "$MACOS_ADDON" "$MACOS_TRUST" "$OUT/NativeAdrenoMetal.bundle" "$OUT/kit"
}

case "${1:-all}" in
  stage) stage ;; turnip) turnip ;; bridge) bridge ;; plugin) plugin ;; finish) finish ;; addon) addon ;;
  all) stage; turnip; bridge; plugin; finish ;;
  run) shift; "$@"; exit $? ;;   # a command in this build's environment (a look at a failed step)
  *) echo "usage: userland/metal/macos/build.sh [stage|turnip|bridge|plugin|finish|addon|all]" >&2; exit 2 ;;
esac
say "step ${1:-all} done"
