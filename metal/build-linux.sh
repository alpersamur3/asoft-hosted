#!/usr/bin/env bash
# build-linux.sh - build the iOS 27 arm64e Metal plug-in bundle on Linux, without Xcode.
#
# Wrapper around userland/metal/build.sh (which already supports Linux through
# scripts/ios/env.sh). Headers come from Apple's Command Line Tools macOS SDK;
# the target stays arm64e-apple-ios27.0 (env.sh default, IOS_TARGET is not set);
# linking goes against the guest's stubs in out/ios27-tbd.
#
# Usage: userland/metal/build-linux.sh [--turnip-patches DIR] [stage|turnip|plugin|finish|addon|all]
#   default step is "all" (stage, turnip, plugin, finish; finish also runs addon).
#   --turnip-patches DIR: DIR holds a file "series" (one patch file name per line,
#   apply order, "#" comments and blank lines ignored). The patches are added to the
#   staged Mesa tree right after the stage step.
# Environment overrides: IOS_SDK, IOS_LD, IOS_CLANG, METAL_VENV, JOBS (max 6),
#   METAL_WORK, METAL_OUT, METAL_DISK (default /mnt/d), METAL_MIN_FREE_GB (default 5).
# Optional folder userland/metal/linux-include: headers the macOS SDK lacks for an
#   iOS target; put in front of CPATH when it holds a file (empty or absent = unused).
# No network access, no sudo.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
BUILD="$ROOT/userland/metal/build.sh"

say() { echo "metal-linux: $*"; }
die() { echo "metal-linux: $*" >&2; exit 1; }
usage() {
  echo "metal-linux: usage: userland/metal/build-linux.sh [--turnip-patches DIR] [stage|turnip|plugin|finish|addon|all]" >&2
  echo "metal-linux: default step is all; see the header of this script for details" >&2
  exit 2
}

# ---- arguments ----
STEP=""
PATCH_DIR=""
while [ $# -gt 0 ]; do
  case "$1" in
    --turnip-patches)
      [ $# -ge 2 ] || usage
      PATCH_DIR="$2"
      shift 2
      ;;
    stage|turnip|plugin|finish|addon|all)
      [ -z "$STEP" ] || usage
      STEP="$1"
      shift
      ;;
    *) usage ;;
  esac
done
STEP=${STEP:-all}

# ---- settings ----
IOS_SDK=${IOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
[ -f "$IOS_SDK/usr/include/stdio.h" ] || die "IOS_SDK has no usr/include/stdio.h: $IOS_SDK"

IOS_LD=${IOS_LD:-/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld}
[ -x "$IOS_LD" ] || die "IOS_LD is not an executable file: $IOS_LD"

TOOLS="$ROOT/out/linux-tools/bin"
mkdir -p "$TOOLS"
ln -sfn /usr/bin/clang-23 "$TOOLS/clang"
ln -sfn /usr/bin/clang++-23 "$TOOLS/clang++"
for t in llvm-ar llvm-objcopy llvm-as llvm-nm; do
  ln -sfn "/usr/bin/$t-23" "$TOOLS/$t"
done
IOS_CLANG=${IOS_CLANG:-$TOOLS/clang}

PATH="$TOOLS:${METAL_VENV:-/root/asoft-macos/venv}/bin:$PATH"
export PATH

JOBS=${JOBS:-6}
if [ "$JOBS" -gt 6 ]; then
  say "JOBS=$JOBS is above 6, using 6"
  JOBS=6
fi

# Optional extra headers for an iOS target that the macOS SDK lacks.
INC="$ROOT/userland/metal/linux-include"
if [ -d "$INC" ] && [ -n "$(find "$INC" -type f -print -quit)" ]; then
  export CPATH="$INC${CPATH:+:$CPATH}"
  say "using extra headers from $INC"
fi

export IOS_SDK IOS_LD IOS_CLANG JOBS

W=${METAL_WORK:-$ROOT/out/metal}
R=$W/root
OUT=${METAL_OUT:-$ROOT/out/userland}
MESA="$R/.cache/mesa-work"
MARKER="$MESA/.git/oneios-extra-applied"

# ---- disk guard ----
room() {
  local disk=${METAL_DISK:-/mnt/d} min=${METAL_MIN_FREE_GB:-5} free
  free=$(df --output=avail -BG "$disk" | tail -n 1 | tr -dc '0-9')
  [ -n "$free" ] || die "cannot read free space of $disk"
  if [ "$free" -lt "$min" ]; then
    echo "metal-linux: only ${free} GB free on $disk, need at least ${min} GB" >&2
    exit 1
  fi
}

# ---- extra Turnip patches ----
NAMES=()
read_series() {
  local series="$PATCH_DIR/series" line
  [ -d "$PATCH_DIR" ] || die "patches folder not found: $PATCH_DIR"
  [ -f "$series" ] || die "no series file in $PATCH_DIR"
  while IFS= read -r line || [ -n "$line" ]; do
    line=${line%$'\r'}
    line=${line#"${line%%[![:space:]]*}"}
    line=${line%"${line##*[![:space:]]}"}
    case "$line" in ''|'#'*) continue ;; esac
    [ -f "$PATCH_DIR/$line" ] || die "series names a missing file: $PATCH_DIR/$line"
    NAMES+=("$line")
  done < "$series"
}

extras() {
  [ -n "$PATCH_DIR" ] || return 0
  local json="$R/scripts/data/adreno-compiler-inputs.json" name done_name n found
  [ -f "$json" ] || die "missing $json (run the stage step first)"
  [ -d "$MESA/.git" ] || die "missing git tree $MESA (run the stage step first)"
  mkdir -p "$R/patches/mesa"

  # A patch applied earlier but dropped from the series cannot be undone alone.
  if [ -f "$MARKER" ]; then
    while IFS= read -r done_name || [ -n "$done_name" ]; do
      [ -n "$done_name" ] || continue
      found=0
      for n in "${NAMES[@]}"; do
        [ "$n" = "$done_name" ] && found=1
      done
      [ "$found" = 1 ] || die "patch $done_name was applied before but is no longer in the series; delete $MESA and stage again"
    done < "$MARKER"
  fi

  for name in "${NAMES[@]}"; do
    cp -f "$PATCH_DIR/$name" "$R/patches/mesa/$name"
    python3 - "$json" "patches/mesa/$name" <<'PY'
import json, sys
path, entry = sys.argv[1], sys.argv[2]
with open(path) as f:
    pins = json.load(f)
if not isinstance(pins.get("patches"), list):
    sys.exit("metal-linux: 'patches' is missing or not a list in " + path)
if entry not in pins["patches"]:
    pins["patches"].append(entry)
    with open(path, "w") as f:
        f.write(json.dumps(pins, indent=2) + "\n")
PY
    if [ -f "$MARKER" ] && grep -qxF -- "$name" "$MARKER"; then
      say "Turnip patch $name: already applied"
    else
      git -C "$MESA" apply "$R/patches/mesa/$name" || die "git apply failed for $name"
      echo "$name" >> "$MARKER"
      say "Turnip patch $name: applied"
    fi
  done
}

# ---- record ----
record() {
  local f="$OUT/NativeAdrenoMetal.linux-build.txt" sdkver n
  mkdir -p "$OUT"
  sdkver=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["Version"])' "$IOS_SDK/SDKSettings.json" 2>/dev/null || echo unknown)
  {
    echo "date (UTC): $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "IOS_SDK: $IOS_SDK"
    echo "SDK version: $sdkver"
    echo "IOS_LD: $IOS_LD"
    echo "ld version: $("$IOS_LD" -v 2>&1 | sed -n 1p || true)"
    echo "clang: $("$IOS_CLANG" --version | sed -n 1p)"
    echo "rustc: $(rustc +1.98.0 --version 2>&1 | sed -n 1p || true)"
    echo "meson: $(meson --version 2>&1 | sed -n 1p || true)"
    echo "JOBS: $JOBS"
    echo "CPATH: ${CPATH:-none}"
    echo "IOS_LINK_SDK (sdk version written into LC_BUILD_VERSION by scripts/ios/ios-ld): ${IOS_LINK_SDK:-not set}"
    echo "BacklightMode.inc: ${METAL_BACKLIGHT_INC:-$ROOT/drivers/brightness/BacklightMode.inc} $(sha256sum "${METAL_BACKLIGHT_INC:-$ROOT/drivers/brightness/BacklightMode.inc}" | cut -d' ' -f1)"
    if [ ${#NAMES[@]} -eq 0 ]; then
      echo "extra Turnip patches: none"
    else
      echo "extra Turnip patches:"
      for n in "${NAMES[@]}"; do
        echo "  $n $(sha256sum "$PATCH_DIR/$n" | cut -d' ' -f1)"
      done
    fi
    echo "mesa-work HEAD: $(git -C "$MESA" rev-parse HEAD)"
  } > "$f"
  say "wrote $f"
}

# ---- steps ----
[ -n "$PATCH_DIR" ] && read_series

do_stage()  { "$BUILD" stage; extras; }
do_turnip() { room; "$BUILD" turnip; }
do_plugin() { room; "$BUILD" plugin; }
do_finish() { "$BUILD" finish; record; }
do_addon()  { "$BUILD" addon; }

case "$STEP" in
  stage)  do_stage ;;
  turnip) do_turnip ;;
  plugin) do_plugin ;;
  finish) do_finish ;;
  addon)  do_addon ;;
  all)    do_stage; do_turnip; do_plugin; do_finish ;;
esac
say "step $STEP done"
