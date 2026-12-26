#!/bin/bash
# Build, check and publish a OneiOS release from this machine, without waiting for GitHub Actions: the runtime
# package, the phone's oneios-tool and the OneOS APK, the same files and checks as .github/workflows/release.yml.
#   scripts/release/release.sh VERSION [--build-only] [--runtime-only | --apk-only] [--skip-tests] [--metal-rt | --metal-legacy] [--metal-dir DIR [--metal-more-dir DIR]... | --no-metal]
#            [--metal-amd-dir DIR | --no-metal-amd] [--no-kit]
#   scripts/bg.sh release scripts/release/release.sh 0.1.14     (it takes 10-20 minutes: run it in tmux)
# VERSION is N.N.N or N.N.N-suffix; the release is the tag vVERSION, made at HEAD (which must be on origin/main).
# Four lanes run at the same time, each with its log in out/release-local/VERSION/logs/:
#   runtime  the Metal plug-in, the capture plug-in, and the four compatibility dylibs built from HEAD (`oneios-tool build guest
#            metal|camera|compat` with output in OUT/guest, its work in out/metal, about 7 minutes after the first),
#            and again for each other iOS build of METAL_TARGETS (iPhone18,2 24A446: OUT/guest-24A446, the same capture
#            plug-in and compat shims; each plug-in build is taken from out/release-cache when its inputs are those of an earlier one:
#            plugin_key, cached_build), then runtime/package.sh VERSION with them as lib/guest/ and lib/guest/<build>/ (METAL_DIR,
#            CAMERA_DIR, REQUIRE_METAL=1, METAL_MORE_DIRS; METAL_BOOT_ADDON=1: each plug-in plus camera and the compatibility dylibs also as the boot addon kernel/gpuaddon,
#            kernel/<build>/gpuaddon, which xnuhost gives an image made by an older runtime, issue #86) and the kernels
#            pinned in kernel/release-kernel.txt (one line
#            each, the first the default; each after it another build's, kernel/<build>/: KERNEL_MORE_DIRS; downloaded and
#            checked as CI does), then the package's checks: drm2kgsl in xnuhost and gpuctl, elf-check.sh, the members, the Metal
#            bundle in runtime.json, and .github/scripts/check-phone-tool.sh;
#            With them, the Galaxy A56's GPU plug-ins (docs/a56-gpu.md 6): oneios-tool build guest radeon
#            with output in OUT/guest-a56 (Mesa radeonsi, the Metal layer, the OpenGL ES layer; about
#            10 minutes the first time, 1.5 GB), as lib/guest/OneiOSRadeonMetal.bundle and OneiOSRadeonGL.bundle beside the
#            Adreno plug-in (METAL_AMD_DIR, REQUIRE_METAL_AMD=1), runtime.json "metal_a56";
#   apk      app/ as it is checked out (its commit must be on the fork's origin/oneios): the guest app, then
#            ./gradlew test assembleFullDebug signed with secrets/oneios-debug.keystore, .github/scripts/check-apk.sh,
#            and the APK's signer must be that key;
#   tests    .github/scripts/check-tracked-files.sh, .github/scripts/check-invariants.sh and the host tests CI runs (each in its own temporary folder).
#   kit      the SAPD kit the phone fetches without a PC (docs/releases.md, "The SAPD kit"): `oneios-tool build kit
#            VERSION --out FILES --work KIT`, which runs the builders the lane always ran (`build guest sapd
#            --component ios,inject`: the phone signer and the inject + compatibility dylibs; no host binary, no
#            Apple file; and `build helpers core`: the signed arm64e oneios-init and oneios-oslog), stages
#            sapd-ios, lib/*.dylib, oneios-init, oneios-oslog and NOTICE, refuses an Apple file and any file that
#            is not a signed arm64 or arm64e Mach-O for iOS, packs with `oneios-tool package archive` and zstd as
#            sapd-kit-VERSION.tar.zst with its .sha256, and checks the archive against the stage. It is a release
#            of its own, sapd-kit-VERSION, uploaded after the main release with the same linked changelog and a
#            line saying the kit is host-tested only; a kit that cannot be built or uploaded fails the release.
#            --no-kit leaves it out (for a machine without the iOS toolchain and ldid).
# Then every .sha256 is checked, the notes are written and the release is published: a draft with every asset first,
# then made public, which creates the tag. The tag's own CI run builds and tests again, and its release job leaves a
# release that exists alone (the plan job's "published from a machine" check), so nothing is uploaded twice.
# --build-only builds and checks, and publishes nothing. --runtime-only and --apk-only are CI's "runtime only" and
# "apk only" (an APK-only release is not marked latest). --skip-tests leaves out the tests lane. By default the Metal
# plug-in is built on metal2vulkan-rt (METAL_RUNTIME=rt, userland/metal/rt; release default since v0.1.38, with real
# XR10/YCbCr conversion in rt 0011/0012); --metal-rt is accepted as an explicit no-op. --metal-legacy selects the old
# 624bab3 fallback; publishing a legacy 624bab3 release (via --metal-legacy or a 624bab3 --metal-dir) is refused unless
# ONEIOS_ALLOW_LEGACY_METAL=1 is set explicitly so a release cannot silently downgrade from metal2vulkan-rt.
# --metal-dir DIR takes a Metal plug-in built before (userland/metal/build.sh's output folder, with camera/ holding
# H9ISP.mediacapture when the capture plug-in goes too) instead of building one; --metal-more-dir DIR (with
# --metal-dir, repeatable) adds another iOS build's (ONEIOS_METAL_TARGET="iPhone18,2 24B156" userland/metal/build.sh); --no-metal makes a runtime without
# them (the phone's Make iOS image then composites on the CPU; the notes say so). The Metal build needs the iOS cross
# toolchain and the guest's stubs (scripts/setup/ios-toolchain.sh says "ok"; docs/building.md section 9).
# --metal-amd-dir DIR takes the A56's GPU plug-ins built before (userland/metal-amd's output folder, out/metal-amd:
# OneiOSRadeonMetal.bundle, gl/OneiOSRadeonGL.bundle, libdrm-2.4.133/) instead of building them; --no-metal-amd leaves
# them out (an A56 then stays on the 2D path: docs/a56-gpu.md 6). Their build needs out/ios16-tbd (docs/building.md,
# "iOS 16.5 stubs"), external/mesa-droidvm and external/Jesvi-iOS.
# The debug key: secrets/oneios-debug.keystore (git-ignored; store and key password "android", alias
# androiddebugkey), the same key as the secret ONEIOS_DEBUG_KEYSTORE_B64 of akshaynexus/OneiOS and akshaynexus/OneOS,
# so an APK from here and one from CI install over each other (docs/releases.md, "The debug key").
# Needs: gh (logged in), git, zstd, keytool, the Android SDK's build-tools 37.0.0 (ANDROID_HOME, or ~/Android/Sdk),
# the NDK runtime/package.sh pins, Rust with aarch64-linux-android, JDK 21, external/virglrenderer
# (scripts/setup/get-references.sh virglrenderer); the kit lane also needs the iOS cross toolchain, ldid and
# codesign_allocate (scripts/setup/ios-toolchain.sh), or --no-kit.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
REPO=akshaynexus/OneiOS
FORK_REPO=akshaynexus/OneOS
KEYSTORE=$ROOT/secrets/oneios-debug.keystore
die() { echo "release: $*" >&2; exit 1; }

VERSION= PUBLISH=1 RUNTIME=1 APK=1 TESTS=1 KIT=1 METAL=build METAL_RT=rt METAL_FROM= METAL_MORE_FROM= METAL_AMD=build METAL_AMD_FROM=
# The iOS builds the Metal plug-in is built for: the default first (lib/guest/), then each other (lib/guest/<build>/;
# userland/metal/hooks/<device>-<build>.json).
METAL_TARGETS=("iPhone18,2 24B156" "iPhone18,2 24A446")
want_dir=0 want_amd=0
for a in "$@"; do
  if [ "$want_dir" = 1 ]; then METAL=dir METAL_FROM=$a want_dir=0; continue; fi
  if [ "$want_dir" = 2 ]; then METAL_MORE_FROM="$METAL_MORE_FROM $a" want_dir=0; continue; fi
  if [ "$want_amd" = 1 ]; then METAL_AMD=dir METAL_AMD_FROM=$a want_amd=0; continue; fi
  case $a in
  --metal-dir) want_dir=1 ;;
  --metal-more-dir) want_dir=2 ;;
  --metal-rt) METAL_RT=rt ;;
  --metal-legacy) METAL_RT= ;;
  --no-metal) METAL=none ;;
  --metal-amd-dir) want_amd=1 ;;
  --no-metal-amd) METAL_AMD=none ;;
  --build-only) PUBLISH=0 ;;
  --runtime-only) APK=0 ;;
  --apk-only) RUNTIME=0 ;;
  --skip-tests) TESTS=0 ;;
  --no-kit) KIT=0 ;;
  -*) die "unknown option $a" ;;
  *) [ -z "$VERSION" ] || die "one VERSION only"; VERSION=${a#v} ;;
  esac
done
[ "$want_dir" = 0 ] || die "--metal-dir and --metal-more-dir need a folder"
[ "$want_amd" = 0 ] || die "--metal-amd-dir needs a folder"
[ -z "$METAL_MORE_FROM" ] || [ "$METAL" = dir ] || die "--metal-more-dir goes with --metal-dir"
more=""
for a in $METAL_MORE_FROM; do
  a=$(cd "$a" 2>/dev/null && pwd) || die "--metal-more-dir: no such folder"
  [ -f "$a/NativeAdrenoMetal.bundle/oneios-target" ] || die "--metal-more-dir $a holds no NativeAdrenoMetal.bundle with its oneios-target"
  more="$more $a"
done
METAL_MORE_FROM=$more
if [ "$METAL_AMD" = dir ]; then
  METAL_AMD_FROM=$(cd "$METAL_AMD_FROM" 2>/dev/null && pwd) || die "--metal-amd-dir: no such folder"
  [ -f "$METAL_AMD_FROM/OneiOSRadeonMetal.bundle/OneiOSRadeonMetal" ] && [ -f "$METAL_AMD_FROM/gl/OneiOSRadeonGL.bundle/OneiOSRadeonGL" ] \
    || die "--metal-amd-dir $METAL_AMD_FROM holds no OneiOSRadeonMetal.bundle and gl/OneiOSRadeonGL.bundle"
fi
if [ "$METAL" = dir ]; then
  METAL_FROM=$(cd "$METAL_FROM" 2>/dev/null && pwd) || die "--metal-dir: no such folder"
  [ -f "$METAL_FROM/NativeAdrenoMetal.bundle/NativeAdrenoMetal" ] || die "--metal-dir $METAL_FROM holds no NativeAdrenoMetal.bundle"
fi
[[ $VERSION =~ ^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z][0-9A-Za-z.]*)?$ ]] \
  || die "usage: scripts/release/release.sh VERSION [--build-only] [--runtime-only | --apk-only] [--skip-tests] [--metal-rt | --metal-legacy] [--metal-dir DIR [--metal-more-dir DIR]... | --no-metal] [--metal-amd-dir DIR | --no-metal-amd] [--no-kit]"
[ "$RUNTIME$APK" != 00 ] || die "--runtime-only and --apk-only together build nothing"
[ "$RUNTIME" != 0 ] || echo "auth add-on: SKIPPED runtime shims and kernel patches (--apk-only explicitly selected)"
# Refuse silent downgrades from metal2vulkan-rt back to legacy 624bab3 (default since v0.1.38; v0.1.37 downgraded by mistake).
METAL_RUNTIME_KIND=none
if [ "$RUNTIME" = 1 ]; then
  case $METAL in
    build) METAL_RUNTIME_KIND=${METAL_RT:-624bab3} ;;
    dir)
      if [ -f "$METAL_FROM/NativeAdrenoMetal.runtime" ]; then
        METAL_RUNTIME_KIND=$(tr -d '[:space:]' < "$METAL_FROM/NativeAdrenoMetal.runtime")
      else
        METAL_RUNTIME_KIND=unknown
      fi
      for a in $METAL_MORE_FROM; do
        if [ -f "$a/NativeAdrenoMetal.runtime" ] && [ "$(tr -d '[:space:]' < "$a/NativeAdrenoMetal.runtime")" = 624bab3 ]; then
          METAL_RUNTIME_KIND=624bab3
        fi
      done ;;
    none) METAL_RUNTIME_KIND=none ;;
  esac
  if [ "$METAL_RUNTIME_KIND" = 624bab3 ]; then
    if [ "$PUBLISH" = 1 ] && [ "${ONEIOS_ALLOW_LEGACY_METAL:-0}" != 1 ]; then
      die "refusing to publish legacy 624bab3 Metal plug-in without explicit owner approval (ONEIOS_ALLOW_LEGACY_METAL=1): metal2vulkan-rt is the release default since v0.1.38"
    fi
    echo "release: WARNING: packaging legacy 624bab3 Metal plug-in (metal2vulkan-rt is the release default)" >&2
  fi
fi
TAG=v$VERSION

# --- What is released: HEAD of main as origin has it, the fork's commit as its origin has it.
for t in gh git zstd keytool sha256sum jq; do command -v "$t" > /dev/null || die "missing $t"; done
SHA=$(git rev-parse HEAD)
git diff --quiet HEAD -- . ':!app' || die "the checkout has uncommitted changes to tracked files: commit or stash them"
git fetch -q origin main
git merge-base --is-ancestor "$SHA" origin/main || die "HEAD $SHA is not on origin/main: push it first"
if [ "$PUBLISH" = 1 ]; then
  gh auth status > /dev/null 2>&1 || die "gh is not logged in"
  ! gh release view "$TAG" --repo "$REPO" > /dev/null 2>&1 || die "release $TAG exists already"
  ! git ls-remote --exit-code --tags origin "refs/tags/$TAG" > /dev/null || die "tag $TAG exists on origin already"
  if [ "$KIT" = 1 ]; then
    ! gh release view "sapd-kit-$VERSION" --repo "$REPO" > /dev/null 2>&1 \
      || die "release sapd-kit-$VERSION exists already (--no-kit leaves the kit out)"
  fi
fi
SDK=
for d in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "$HOME/Android/Sdk" "$HOME/Library/Android/sdk"; do
  [ -n "$d" ] && [ -x "$d/build-tools/37.0.0/apksigner" ] && { SDK=$d; break; }
done
# The NDK runtime/package.sh pins (it finds it there itself; check-phone-tool.sh needs it named).
if [ -z "${ANDROID_NDK_ROOT:-}" ]; then
  for d in "$SDK" "$HOME/Android/Sdk" "$HOME/Library/Android/sdk"; do
    [ -n "$d" ] && [ -f "$d/ndk/28.2.13676358/source.properties" ] && { ANDROID_NDK_ROOT=$d/ndk/28.2.13676358; break; }
  done
fi
[ "$RUNTIME" = 0 ] || [ -n "${ANDROID_NDK_ROOT:-}" ] || die "no NDK 28.2.13676358 (set ANDROID_NDK_ROOT)"
export ANDROID_NDK_ROOT
# rustup's cargo first: the Metal bridge's build runs `cargo +1.98.0`, which only rustup's proxy takes. A run under
# tmux started from ssh had /usr/bin/cargo first (the distribution's, no rustup): v0.1.24's first run stopped in the
# runtime lane with "error: no such command: `+1.98.0`".
[ ! -x "$HOME/.cargo/bin/rustup" ] || export PATH="$HOME/.cargo/bin:$PATH"
if [ "$APK" = 1 ]; then
  [ -n "$SDK" ] || die "no Android SDK with build-tools 37.0.0 (set ANDROID_HOME)"
  # Gradle finds the SDK only by ANDROID_HOME or local.properties: a run under tmux started from ssh has neither
  # (v0.1.21's first run: "SDK location not found" in the guest's build).
  export ANDROID_HOME=$SDK
  [ -f "$KEYSTORE" ] || die "no $KEYSTORE (docs/releases.md, \"The debug key\")"
  FORK_BRANCH=$(git config -f .gitmodules submodule.app.branch)
  FORK_COMMIT=$(git -C app rev-parse HEAD)
  git -C app diff --quiet HEAD || die "app/ has uncommitted changes"
  git -C app fetch -q origin "$FORK_BRANCH"
  git -C app merge-base --is-ancestor "$FORK_COMMIT" FETCH_HEAD \
    || die "app/ at $FORK_COMMIT is not on the fork's origin/$FORK_BRANCH: push it first"
  KEY_SHA=$(keytool -list -v -keystore "$KEYSTORE" -storepass android -alias androiddebugkey \
    | sed -n 's/^[[:space:]]*SHA256: //p' | tr -d ':' | tr 'A-F' 'a-f')
  [ -n "$KEY_SHA" ] || die "$KEYSTORE has no androiddebugkey with the password android"
fi

OUT=$ROOT/out/release-local/$VERSION
LOGS=$OUT/logs
rm -rf "$OUT"; mkdir -p "$OUT/files" "$LOGS"
echo "release: $TAG at $SHA${FORK_COMMIT:+, app/ $FORK_COMMIT}; logs in $LOGS"

# --- The lanes.
# The plug-ins' build cache (2026-11-25): a release whose plug-in inputs are those of an earlier build takes that build
# (a reflink copy on btrfs: no time, no space) instead of building it again; each built one is kept in
# out/release-cache/NAME/KEY/ (the newest 3 of each NAME). The key (plugin_key WHAT...): the git tree of HEAD at each
# path, each `ext:NAME` reference checkout's commit and its count of changed files, and the toolchain (rustc 1.98,
# clang, the iOS SDKs). Before it every release built the Metal plug-in twice (27.0.1, 27.2.1): 10-20 minutes for a
# runtime change that did not touch them. --metal-dir and --metal-amd-dir still take a folder as they are.
plugin_key() {
  local p e
  {
    for p in "$@"; do
      case $p in
        ext:*) e=${p#ext:}; echo "$e $(git -C "external/$e" rev-parse HEAD 2>/dev/null) $(git -C "external/$e" status --porcelain 2>/dev/null | wc -l)" ;;
        */*|*.*) echo "$p $(git rev-parse "HEAD:$p" 2>/dev/null)" ;;
        *) echo "$p" ;; # a target or a name
      esac
    done
    rustc +1.98.0 --version 2>/dev/null || true
    clang --version 2>/dev/null | head -n 1 || true
    ls -d "$HOME"/.config/swiftpm/swift-sdks/*/ 2>/dev/null || true
  } | sha256sum | cut -c1-16
}
cached_build() { # NAME KEY OUT COMMAND...
  local name=$1 key=$2 out=$3; shift 3
  local c=$ROOT/out/release-cache/$name/$key
  if [ -d "$c" ]; then
    rm -rf "$out"; mkdir -p "$(dirname "$out")"
    cp -a --reflink=auto "$c" "$out"
    echo "$name: the inputs of an earlier build ($key): taken from out/release-cache, not built"
    return 0
  fi
  "$@"
  rm -rf "$c.part"; mkdir -p "$(dirname "$c")"
  cp -a --reflink=auto "$out" "$c.part" && mv "$c.part" "$c"
  ls -dt "$ROOT/out/release-cache/$name"/*/ 2>/dev/null | tail -n +4 | while read -r old; do rm -rf "$old"; done
  echo "$name: built; kept as out/release-cache/$name/$key"
}
a56_build() { # OUT
  . scripts/lib/oneios-tool.sh && oneios_tool "$ROOT"
  "$ONEIOS_TOOL" build guest radeon --out "$1"
}

lane_runtime() {
  local k=$ROOT/out/release-local/kernel
  KERNEL_DIR=$OUT/no-kernel
  # kernel/release-kernel.txt: one "TAG SHA256" line per kernel; the first is the default (24B156's, kernel/), each
  # line after it another iOS build's (iOS 27.0.1's 24A446: kernel/24A446/, runtime/package.sh KERNEL_MORE_DIRS)
  local more_kernels=""
  if [ -n "${ONEIOS_RELEASE_KERNEL_24A446:-}${ONEIOS_RELEASE_KERNEL_24B156:-}" ]; then
    [ -n "${ONEIOS_RELEASE_KERNEL_24A446:-}" ] && [ -n "${ONEIOS_RELEASE_KERNEL_24B156:-}" ] ||
      { echo "release: set both local kernel directories"; return 1; }
    KERNEL_DIR=$(cd "$ONEIOS_RELEASE_KERNEL_24B156" && pwd) || return 1
    more_kernels=$(cd "$ONEIOS_RELEASE_KERNEL_24A446" && pwd) || return 1
    [[ $more_kernels != *[[:space:]]* && $KERNEL_DIR != "$more_kernels" ]] ||
      { echo "release: expected two distinct local kernel directories; 24A446 path cannot contain whitespace"; return 1; }
    local dir
    for dir in "$KERNEL_DIR" "$more_kernels"; do
      [ -s "$dir/xnu.macho" ] && [ -s "$dir/xnu.macho.build.json" ] ||
        { echo "release: local kernel or build record missing in $dir"; return 1; }
    done
    echo "release: using local source-built kernel inputs; package and auth checks still apply"
  elif [ -s kernel/release-kernel.txt ]; then
    local ktag ksha f n=0 dir
    while read -r ktag ksha; do
      [ -n "$ktag" ] || continue
      f=$(ls "$k/dl/$ktag"/xnu-*.tar.zst 2>/dev/null | head -n 1 || true)
      if [ -z "$f" ] || [ "$(sha256sum "$f" | cut -d' ' -f1)" != "$ksha" ]; then
        rm -rf "$k/dl/$ktag"; mkdir -p "$k/dl/$ktag"
        gh release download "$ktag" --repo "$REPO" --pattern 'xnu-*.tar.zst' --dir "$k/dl/$ktag"
        f=$(ls "$k/dl/$ktag"/xnu-*.tar.zst)
      fi
      echo "$ksha  $f" | sha256sum -c -
      if [ "$n" = 0 ]; then dir=$OUT/kernel; KERNEL_DIR=$dir; else dir=$OUT/kernel-$n; more_kernels="$more_kernels $dir"; fi
      mkdir -p "$dir"; zstd -dc "$f" | tar -x -C "$dir"
      n=$((n + 1))
    done < kernel/release-kernel.txt
  else
    echo "no kernel pinned in kernel/release-kernel.txt: runtime only"
  fi
  test -f external/virglrenderer/src/drm/drm2kgsl/drm2kgsl_renderer.c \
    || { echo "no external/virglrenderer with drm2kgsl (scripts/setup/get-references.sh virglrenderer)"; return 1; }
  # The guest's plug-ins as lib/guest/ (the phone's Make iOS image seeds them): built from HEAD, or --metal-dir's.
  # Every target of METAL_TARGETS after the first (the default, iPhone18,2 24B156) is another iOS build's plug-in,
  # lib/guest/<build>/ (runtime/package.sh METAL_MORE_DIRS), with the same capture plug-in (it has no build's addresses).
  local guest=() g=$OUT/guest more_metal="" target t
  # The tools the plug-ins' builds run, by tree (oneios-tool ios ... and its crates; not Cargo.lock: a crate added
  # elsewhere in the workspace changes it and would rebuild every plug-in for nothing, 2026-11-25).
  local tools=(scripts/ios scripts/lib/oneios-tool.sh tools/oneios-tool/crates/oneios-ios
    tools/oneios-tool/crates/oneios-common tools/oneios-tool/crates/oneios-json tools/oneios-tool/crates/oneios-sym
    tools/oneios-tool/crates/oneios-image tools/oneios-tool/crates/oneios-tweaks)
  local metal_in=(userland/metal drivers/brightness "${tools[@]}" ext:NativeMetal ext:metal2vulkan ext:mesa-droidvm
    ext:Droid-VM-UniXNU ext:NativeAdreno ext:AdrenoPM4 ext:NativeMobileDisplay)
  case $METAL in
    build)
      . scripts/lib/oneios-tool.sh && oneios_tool "$ROOT"
      local rt_args=()
      [ "$METAL_RT" = rt ] || rt_args=(--no-metal-rt)
      cached_build "metal-${METAL_RT:-default}-${METAL_TARGETS[0]#* }" "$(plugin_key "${METAL_TARGETS[0]}" "$METAL_RT" "${metal_in[@]}")" "$g" \
        "$ONEIOS_TOOL" build guest metal --build "${METAL_TARGETS[0]#* }" --out "$g" "${rt_args[@]}"
      cached_build camera "$(plugin_key camera userland/camera "${tools[@]}")" "$g/camera" "$ONEIOS_TOOL" build guest camera --build "${METAL_TARGETS[0]#* }" --out "$g"
      cached_build compat "$(plugin_key compat tools/sapd/compat tools/sapd/fairplay_serve.c tools/oneios-tool/crates/oneios-tool/src/build_sapd.rs "${tools[@]}")" "$g/compat" \
        "$ONEIOS_TOOL" build guest compat --out "$g/compat"
      "$ONEIOS_TOOL" ios addon "$g/NativeAdrenoMetal.gpuaddon" --metal "$g/NativeAdrenoMetal.bundle" --camera "$g/camera/H9ISP.mediacapture" --compat "$g/compat"
      for target in "${METAL_TARGETS[@]:1}"; do
        t=$g-${target#* }
        cached_build "metal-${METAL_RT:-default}-${target#* }" "$(plugin_key "$target" "$METAL_RT" "${metal_in[@]}")" "$t" \
          "$ONEIOS_TOOL" build guest metal --build "${target#* }" --out "$t" "${rt_args[@]}"
        rm -rf "$t/camera"; cp -R "$g/camera" "$t/camera"
        "$ONEIOS_TOOL" ios addon "$t/NativeAdrenoMetal.gpuaddon" --metal "$t/NativeAdrenoMetal.bundle" --camera "$t/camera/H9ISP.mediacapture" --compat "$g/compat"
        more_metal="$more_metal $t"
      done
      guest=(METAL_DIR="$g" CAMERA_DIR="$g/camera" REQUIRE_METAL=1 METAL_BOOT_ADDON=1) ;;
    dir)
      guest=(METAL_DIR="$METAL_FROM" REQUIRE_METAL=1)
      [ ! -f "$METAL_FROM/camera/H9ISP.mediacapture" ] || guest+=(CAMERA_DIR="$METAL_FROM/camera")
      [ ! -f "$METAL_FROM/NativeAdrenoMetal.gpuaddon" ] || guest+=(METAL_BOOT_ADDON=1)
      more_metal=${METAL_MORE_FROM:-} ;;
    none)
      echo "auth add-on: SKIPPED Apple ID shim and FairPlay companion (--no-metal explicitly selected)"
      [ "$PUBLISH" = 0 ] || { echo "release: use --build-only for a runtime without auth add-ons"; return 1; } ;;
  esac
  # the Galaxy A56's GPU plug-ins beside the Adreno one (docs/a56-gpu.md 6): built from HEAD, or --metal-amd-dir's
  local ga=$OUT/guest-a56
  case $METAL_AMD in
    build)
      cached_build metal-a56 "$(plugin_key a56 userland/metal-amd tools/oneios-tool/crates/oneios-tool/src/build_guest.rs "${tools[@]}" ext:mesa-droidvm)" "$ga" a56_build "$ga"
      guest+=(METAL_AMD_DIR="$ga" REQUIRE_METAL_AMD=1) ;;
    dir) guest+=(METAL_AMD_DIR="$METAL_AMD_FROM" REQUIRE_METAL_AMD=1) ;;
    none) echo "--no-metal-amd: no A56 GPU plug-ins in this runtime" ;;
  esac
  . scripts/lib/oneios-tool.sh && oneios_tool "$ROOT"
  env ${guest[@]+"${guest[@]}"} METAL_MORE_DIRS="$more_metal" KERNEL_MORE_DIRS="$more_kernels" OUT_DIR="$OUT/files" KERNEL_DIR="$KERNEL_DIR" "$ONEIOS_TOOL" build package "$VERSION"
  local a=$OUT/files/oneios-runtime-$VERSION-arm64.tar.zst d=$OUT/runtime-unpacked b
  rm -rf "$d"; mkdir -p "$d"; zstd -dc "$a" | tar -x -C "$d"
  for b in bin/xnuhost bin/gpuctl; do
    if strings "$d/$b" | grep -q 'this build has no drm2kgsl'; then echo "$b was built without drm2kgsl"; return 1; fi
  done
  runtime/package/elf-check.sh "$d"
  zstd -dc "$a" | tar -t > "$OUT/members.txt"
  if grep -Ev '^(runtime\.json|NOTICE|LICENSE|(bin|lib|scripts)/[^/].*|kernel/([0-9A-Z]+/)?(xnu\.macho(\.build\.json)?|gpuaddon(\.cdhashes)?))$' "$OUT/members.txt"; then
    echo "the package has members outside the runtime's folders (above)"; return 1
  fi
  [ "$(head -n 1 "$OUT/members.txt")" = runtime.json ] || { echo "runtime.json is not the first member"; return 1; }
  if [ "$METAL" != none ]; then
    "$ONEIOS_TOOL" ios check-release-addons "$d" --source "$ROOT" ||
      { echo "release: auth add-on incomplete; do not publish (rebuild the guest add-ons and kernels)"; return 1; }
  fi
  # the Metal bundle as runtime.json names it (`package manifest` checked its files against its record): for the notes
  if [ "$METAL" != none ]; then
    . scripts/lib/oneios-tool.sh && oneios_tool "$ROOT"
    "$ONEIOS_TOOL" json get "$d/runtime.json" metal.target > "$OUT/metal.txt" \
      || { echo "runtime.json names no Metal plug-in"; return 1; }
    "$ONEIOS_TOOL" json get "$d/runtime.json" metal.cdhashes >> "$OUT/metal.txt"
    "$ONEIOS_TOOL" json get --default none "$d/runtime.json" camera.cdhash >> "$OUT/metal.txt"
    case $METAL_RUNTIME_KIND in
      rt) echo "metal2vulkan-rt" ;;
      624bab3) echo "624bab3 (legacy)" ;;
      *) echo "$METAL_RUNTIME_KIND" ;;
    esac >> "$OUT/metal.txt"
    echo "runtime: Metal plug-in ($(sed -n 4p "$OUT/metal.txt")) for $(head -n 1 "$OUT/metal.txt"), capture plug-in $(sed -n 3p "$OUT/metal.txt")"
  fi
  if [ "$METAL_AMD" != none ]; then
    . scripts/lib/oneios-tool.sh && oneios_tool "$ROOT"
    "$ONEIOS_TOOL" json get "$d/runtime.json" metal_a56.target > "$OUT/metal-a56.txt" \
      || { echo "runtime.json names no A56 GPU plug-ins (metal_a56)"; return 1; }
    "$ONEIOS_TOOL" json get "$d/runtime.json" metal_a56.cdhashes >> "$OUT/metal-a56.txt"
    echo "runtime: the A56's GPU plug-ins for $(head -n 1 "$OUT/metal-a56.txt")"
  fi
  OUT_DIR=$OUT/files .github/scripts/check-phone-tool.sh "$VERSION"
  echo "runtime: $(wc -l < "$OUT/members.txt") members, kernel $( [ -f "$KERNEL_DIR/xnu.macho" ] && echo in || echo none)"
}

lane_apk() {
  local bt=$SDK/build-tools/37.0.0 src=app/app-android/app/build/outputs/apk/full/debug/app-full-debug.apk
  app/scripts/build-guest-manager.sh --debug
  rm -f "$src"
  local apk_workers=${JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN)}
  ( cd app/app-android && ./gradlew --no-daemon --max-workers="$apk_workers" test assembleFullDebug \
      -Pandroid.injected.signing.store.file="$KEYSTORE" -Pandroid.injected.signing.store.password=android \
      -Pandroid.injected.signing.key.alias=androiddebugkey -Pandroid.injected.signing.key.password=android )
  [ -s "$src" ] || { echo "no $src"; return 1; }
  local badging vname vcode name signer
  badging=$("$bt/aapt2" dump badging "$src" | sed -n 1p)
  echo "$badging"
  vname=$(sed -n "s/.* versionName='\([^']*\)'.*/\1/p" <<< "$badging")
  vcode=$(sed -n "s/.* versionCode='\([0-9]*\)'.*/\1/p" <<< "$badging")
  [ -n "$vname" ] && [ -n "$vcode" ] || { echo "no versionName or versionCode in the APK"; return 1; }
  [ "$vcode" -gt 143 ] || { echo "versionCode $vcode did not grow past v0.1.10's 143"; return 1; }
  signer=$("$bt/apksigner" verify --print-certs "$src" | sed -n 's/^.*[Ss]igner[^:]*: certificate SHA-256 digest: //p; s/^Signer #1 certificate SHA-256 digest: //p' | sort -u)
  [ "$signer" = "$KEY_SHA" ] || { echo "the APK is signed by $signer, not by $KEYSTORE ($KEY_SHA)"; return 1; }
  name=OneOS-oneios-$vname-debug.apk
  cp "$src" "$OUT/files/$name"
  ( cd "$OUT/files" && sha256sum "$name" > "$name.sha256" )
  .github/scripts/check-apk.sh "$OUT/files/$name" app/app-android/packages
  printf '%s\n%s\n%s\n' "$name" "$vname" "$vcode" > "$OUT/apk.txt"
  echo "apk: $name, versionName $vname, versionCode $vcode, signer $signer"
}

lane_tests() {
  .github/scripts/check-tracked-files.sh
  .github/scripts/check-invariants.sh
  git ls-files -z '*.sh' | xargs -0 -n1 bash -n
  if command -v shellcheck > /dev/null; then
    # shellcheck disable=SC2046
    shellcheck -S error $(git ls-files 'kernel/*.sh' 'runtime/*.sh' '.github/*.sh' 'scripts/release/*.sh')
  else
    echo "note: no shellcheck here (CI runs it)"
  fi
  runtime/package/elf-check-test.sh
  runtime/package/test.sh
  kernel/tests/host.sh
  local t
  for t in $(git ls-files '*/tests/host.sh' | grep -v '^kernel/'); do echo "== $t"; "$t"; done
}

lane_kit() {
  local k=$OUT/kit
  rm -rf "$k"
  . scripts/lib/oneios-tool.sh && oneios_tool "$ROOT"
  # The whole kit build is `oneios-tool build kit`: the two builders it runs, the stage, the checks, the archive
  # and its .sha256, and the check that the archive holds the stage's files. It ends with
  # "kit: sapd-kit-VERSION.tar.zst, N files, SHA-256 ...". Publishing stays in this script.
  "$ONEIOS_TOOL" build kit "$VERSION" --out "$OUT/files" --work "$k"
}

declare -A PIDS=()
# Each lane with job control on (set -m): without it bash starts a background command with SIGINT and SIGQUIT
# ignored, every process of the lane inherits that, and the fork's OneiosScriptTest (xnuhost's stand-in must not ignore
# them) failed here and passes in CI's foreground steps (v0.1.20, 2026-11-23). lane_apk's Gradle runs with --no-daemon:
# a daemon left by such a run (or by anyone's background job) keeps the ignored signals, and its test workers inherit
# them (the second v0.1.20 run reused one). Stdin is /dev/null: a lane in its own process group never reads the
# terminal.
start() {
  local n=$1
  set -m
  ( set -euo pipefail; "lane_$n" ) < /dev/null > "$LOGS/$n.log" 2>&1 &
  PIDS[$n]=$!
  set +m
  echo "release: $n started (log $LOGS/$n.log)"
}
[ "$RUNTIME" = 0 ] || start runtime
[ "$APK" = 0 ] || start apk
[ "$TESTS" = 0 ] || start tests
[ "$KIT" = 0 ] || start kit
trap 'kill "${PIDS[@]}" 2>/dev/null || true' INT TERM
failed=()
for n in "${!PIDS[@]}"; do
  if wait "${PIDS[$n]}"; then echo "release: $n ok"; else failed+=("$n"); echo "release: $n FAILED, the end of $LOGS/$n.log:"; tail -n 25 "$LOGS/$n.log" | sed 's/^/    /'; fi
done
[ ${#failed[@]} = 0 ] || die "failed: ${failed[*]}: nothing was published"

# --- The files and their checksums.
cd "$OUT/files"
files=()
if [ "$RUNTIME" = 1 ]; then
  files+=("oneios-runtime-$VERSION-arm64.tar.zst" "oneios-runtime-$VERSION-arm64.tar.zst.sha256"
          "oneios-tool-$VERSION-android-arm64" "oneios-tool-$VERSION-android-arm64.sha256")
fi
if [ "$APK" = 1 ]; then
  { read -r APK_FILE; read -r APK_NAME; read -r APK_CODE; } < "$OUT/apk.txt"
  files+=("$APK_FILE" "$APK_FILE.sha256")
fi
for f in "${files[@]}"; do case $f in *.sha256) sha256sum -c "$f" ;; esac; done
ls -l "${files[@]}"
cd "$ROOT"

# --- The notes: the changelog since the last release tag (every commit, linked), and a line only when a lane was left
# out. The asset list is not repeated here (GitHub lists the assets); the categorised changelog with what was
# phone-booted vs host-tested is edited in by hand after publishing (CLAUDE.md, "Always include a changelog").
# The last release tag is the newest v* tag that exists on origin: this checkout also holds fork tags (v1.0.0, v0.1.65
# from git fetch <fork>; 2026-12-03 the notes picked v1.0.0 and GitHub refused the 197 KB body).
PREV_TAG=
for t in $(git tag --list 'v[0-9]*' --sort=-v:refname | grep -vx "v$VERSION"); do
  if git ls-remote --exit-code --tags origin "refs/tags/$t" >/dev/null 2>&1; then PREV_TAG=$t; break; fi
done
[ -n "$PREV_TAG" ] || echo "release: no v* tag on origin yet: notes only" >&2
# The linked changelog every note of this release carries (AGENTS.md, "Always include a changelog with commit/PR
# links on updates"): the header, the full-diff link and one linked line per commit since the last release tag.
changelog() {
  [ -n "$PREV_TAG" ] || return 0
  echo "## Changelog since $PREV_TAG"
  echo
  echo "Full diff: [$PREV_TAG...v$VERSION](https://github.com/$REPO/compare/$PREV_TAG...$SHA)."
  echo
  # One line per commit, linked to the commit, and to the pull request when the subject names one ("(#NNN)").
  # The fields are separated by the unit separator so a subject may hold any printable character.
  git log --no-merges --format="%s%x1f%H%x1f%h" "$PREV_TAG..$SHA" |
    while IFS=$'\x1f' read -r subject full short; do
      pr=""
      case $subject in
        *"(#"*) pr=${subject##*"(#"}; pr=${pr%%")"*}; pr=" ([#$pr](https://github.com/$REPO/pull/$pr))" ;;
      esac
      echo "- $subject ([$short](https://github.com/$REPO/commit/$full))$pr"
    done
}
{
  changelog
  [ "$RUNTIME" = 1 ] || echo "- **No runtime** in this release (built as \"apk only\"): it is not marked latest."
  [ "$RUNTIME" = 0 ] || [ "${METAL_RUNTIME_KIND:-}" != 624bab3 ] || echo "- **Legacy Metal runtime \`624bab3\`** in this runtime, not \`metal2vulkan-rt\` (owner-approved: \`ONEIOS_ALLOW_LEGACY_METAL=1\`)."
  [ "$RUNTIME" = 0 ] || [ -s "$OUT/metal.txt" ] || echo "- **No Metal plug-in** in this runtime (built with \`--no-metal\`): an image made with it composites on the CPU."
  [ "$APK" = 1 ] || echo "- **No APK** in this release (built as \"runtime only\")."
  [ "$KIT" = 1 ] || echo "- **No SAPD kit** for this version (built with \`--no-kit\`): the phone cannot fetch the SAPD kit of $VERSION."
  if [ "$APK" = 1 ]; then
    printf '\nOneOS APK: versionName **%s**, versionCode **%s**.\n' "$APK_NAME" "$APK_CODE"
  fi
} > "$OUT/notes.md"
cat "$OUT/notes.md"

if [ "$PUBLISH" = 0 ]; then
  echo "release: built and checked in $OUT/files (--build-only: nothing published)"
  exit 0
fi

# --- Publish: a draft with every asset, then public (which makes the tag at $SHA).
flags=()
[[ $VERSION == *-* ]] && flags+=(--prerelease)
[ "$RUNTIME" = 1 ] || flags+=(--latest=false)
if [ "$RUNTIME" = 1 ]; then title="OneiOS runtime $VERSION"; else title="OneiOS $VERSION"; fi
[ "$APK" = 0 ] || title="$title, OneOS $APK_NAME"
paths=(); for f in "${files[@]}"; do paths+=("$OUT/files/$f"); done
gh release create "$TAG" --repo "$REPO" --draft --target "$SHA" --title "$title" "${flags[@]}" \
  --notes-file "$OUT/notes.md" "${paths[@]}"
gh release edit "$TAG" --repo "$REPO" --draft=false
have=$(gh release view "$TAG" --repo "$REPO" --json assets --jq '.assets[] | "\(.name) \(.digest)"')
for f in "${files[@]}"; do
  want="sha256:$(sha256sum "$OUT/files/$f" | cut -d' ' -f1)"
  [ "$(awk -v n="$f" '$1 == n { print $2 }' <<< "$have")" = "$want" ] || die "$f on $TAG is not the file built here"
done
git fetch -q origin "refs/tags/$TAG:refs/tags/$TAG"
[ "$(git rev-parse "refs/tags/$TAG^{commit}")" = "$SHA" ] || die "tag $TAG is not at $SHA"
gh release view "$TAG" --repo "$REPO" --json url,assets --jq '.url, (.assets[] | "  \(.name) \(.size)")'
echo "release: $TAG published; its CI run builds and tests again and uploads nothing"

# --- The SAPD kit: a release of its own, after the main one (docs/releases.md, "The SAPD kit"). It is a
# pre-release so that it never becomes `releases/latest`, which the app reads for the runtime package. Its notes
# carry the same linked changelog as the main release, what the kit is, and that it is host-tested only. A kit that
# cannot be uploaded fails the release, as one that could not be built did.
if [ "$KIT" = 1 ]; then
  kit=sapd-kit-$VERSION
  {
    changelog
    [ -z "$PREV_TAG" ] || echo
    echo "The files the OneiOS app needs to build the storefront-signing (SAPD) service add-on on the phone, without a PC: sapd-ios, the inject and compatibility dylibs under lib/, the signed arm64e oneios-init and oneios-oslog, and NOTICE. It holds nothing of Apple's: the phone fetches Apple's four SAP files itself and verifies their sizes and SHA-256 (oneios-tool sapd kit-fetch). It is not part of the runtime package."
    echo
    echo "**Host-tested only**: this kit was built and checked on the build host (every file a signed arm64 or arm64e Mach-O for iOS, the archive checked against its stage); it was not booted on a phone for this release."
    echo
    echo "The categorised changelog of the release this kit belongs to, with what was phone-booted and what was not, is in the notes of [v$VERSION](https://github.com/$REPO/releases/tag/v$VERSION)."
  } > "$OUT/kit-notes.md"
  gh release create "$kit" --repo "$REPO" --prerelease --target "$SHA" --title "OneiOS SAPD kit $VERSION" \
    --notes-file "$OUT/kit-notes.md" \
    "$OUT/files/$kit.tar.zst" "$OUT/files/$kit.tar.zst.sha256"
  have=$(gh release view "$kit" --repo "$REPO" --json assets --jq '.assets[] | "\(.name) \(.digest)"')
  for f in "$kit.tar.zst" "$kit.tar.zst.sha256"; do
    want="sha256:$(sha256sum "$OUT/files/$f" | cut -d' ' -f1)"
    [ "$(awk -v n="$f" '$1 == n { print $2 }' <<< "$have")" = "$want" ] || die "$f on $kit is not the file built here"
  done
  gh release view "$kit" --repo "$REPO" --json url,assets --jq '.url, (.assets[] | "  \(.name) \(.size)")'
  echo "release: $kit published; SHA-256 $(cut -d' ' -f1 "$OUT/files/$kit.tar.zst.sha256")"
fi
