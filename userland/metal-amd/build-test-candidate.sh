#!/usr/bin/env bash
# Build a test-only Xclipse candidate from the checked-out RadeonSI source.
set -euo pipefail

target='iPhone10,3 20F66'
payload=(
  SOURCE.txt
  OneiOSRadeonMetal.bundle/Info.plist
  OneiOSRadeonMetal.bundle/oneios-target
  OneiOSRadeonMetal.bundle/OneiOSRadeonMetal
  OneiOSRadeonMetal.bundle/libOneiOSRadeonAir.dylib
  OneiOSRadeonGL.bundle/Info.plist
  OneiOSRadeonGL.bundle/oneios-target
  OneiOSRadeonGL.bundle/OneiOSRadeonGL
  OneiOSRadeonMetal.gpuaddon
  OneiOSRadeonMetal.gpuaddon.cdhashes
  OneiOSRadeonMetal.check.txt
  OneiOSRadeonGL.check.txt
)
fail() { printf 'radeonsi candidate: %s\n' "$*" >&2; exit 1; }
checksum() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$@"
  else shasum -a 256 "$@"; fi
}
verify() (
  cd "$1"
  for file in "${payload[@]}" SHA256SUMS; do
    [ -f "$file" ] && [ ! -L "$file" ] && [ -s "$file" ] || fail "missing or invalid $file"
  done
  for bundle in OneiOSRadeonMetal.bundle OneiOSRadeonGL.bundle; do
    [ ! -L "$bundle" ] || fail "symlinked bundle: $bundle"
    [ "$(cat "$bundle/oneios-target")" = "$target" ] || fail "$bundle is not tagged $target"
  done
  grep -Fxq "guest=$target" SOURCE.txt || fail 'wrong guest build in SOURCE.txt'
  grep -Fxq 'kind=test-only' SOURCE.txt || fail 'missing test-only marker'
  LC_ALL=C grep -Eq '^commit=[0-9a-f]{40}$' SOURCE.txt || fail 'missing source commit in SOURCE.txt'
  # Regenerate from the fixed list: do not trust paths supplied by a downloaded manifest.
  checksum "${payload[@]}" | cmp -s SHA256SUMS - || fail 'SHA-256 mismatch'
)

if [ "$#" -eq 2 ] && [ "$1" = verify ]; then
  verify "$2"
  printf 'Verified Xclipse candidate targets and checksums (%s)\n' "$target"
  exit 0
fi
[ "$#" -eq 2 ] && [ "$1" = build ] ||
  fail "usage: $0 build OUTPUT_DIR | verify CANDIDATE_DIR"

root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
export IOS_TBD="${IOS_TBD:-$root/out/ios16-tbd}"
[ -s "$IOS_TBD/usr/lib/libSystem.B.tbd" ] ||
  fail 'provide your local 20F66 iOS 16.5 stubs in IOS_TBD (see docs/building.md); do not upload them'
[ -z "$(git status --porcelain --untracked-files=normal)" ] ||
  fail 'use a clean committed source checkout so the recorded commit identifies the build'
commit=$(git rev-parse HEAD)
mkdir -p "$(dirname "$2")"
parent=$(cd "$(dirname "$2")" && pwd)
out="$parent/$(basename "$2")"
[ ! -e "$out" ] && [ ! -L "$out" ] || fail "output already exists: $out"
# Existing cross-compiler wrappers interpolate paths into shell commands.
case "$root:$parent:$IOS_TBD" in
  *[!A-Za-z0-9_./:-]*) fail 'use absolute, shell-safe toolchain/checkout/output paths';;
esac
case "$IOS_TBD" in /*) ;; *) fail 'IOS_TBD must be absolute';; esac
export IOS_MIN=16.5 IOS_TARGET=arm64-apple-ios16.5
. "$root/scripts/ios/env.sh"
case "$IOS_LD" in *[!A-Za-z0-9_./-]*) fail 'IOS_LD must be a shell-safe linker path';; esac

work=$(mktemp -d "$parent/.radeonsi-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
export METAL_AMD_OUT="$work/build" METAL_AMD_GL_OUT="$work/build/gl"
builder="$root/userland/metal-amd"
# Build the pinned RadeonSI tree, then Metal and the GL add-on from that same Mesa build.
# The existing helpers perform signing and Mach-O import validation.
bash "$builder/build.sh" mesa
bash "$builder/air/build.sh" plugin "$METAL_AMD_OUT/build-ios"
dest="$work/candidate"
mkdir "$dest"
cp -R "$METAL_AMD_OUT/OneiOSRadeonMetal.bundle" "$METAL_AMD_GL_OUT/OneiOSRadeonGL.bundle" "$dest/"
cp "$METAL_AMD_OUT/OneiOSRadeonMetal.gpuaddon" "$METAL_AMD_OUT/OneiOSRadeonMetal.gpuaddon.cdhashes" \
  "$METAL_AMD_OUT/OneiOSRadeonMetal.check.txt" "$METAL_AMD_GL_OUT/OneiOSRadeonGL.check.txt" "$dest/"
{
  printf 'kind=test-only\nguest=%s\ncommit=%s\narch=arm64\n' "$target" "$commit"
  printf 'mesa=%s\n' "$(git -C "$METAL_AMD_OUT/mesa" rev-parse HEAD)"
  printf 'radeonsi_patch_sha256=%s\n' "$(checksum "$builder/patches/mesa/0005-oneios-radeonsi-screen.patch" | cut -d' ' -f1)"
} > "$dest/SOURCE.txt"
( cd "$dest"; checksum "${payload[@]}" > SHA256SUMS )
verify "$dest"
mv "$dest" "$out"
printf 'Verified test-only Xclipse candidate: %s\n' "$out"
