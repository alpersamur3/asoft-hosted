#!/bin/bash
# Remove build outputs and caches of this checkout. Dry run unless --yes: it lists what it would remove and the size.
#
#   ./clean.sh [--yes] [CATEGORY...]
#
# Categories (default: build):
#   build      cargo target/ dirs (runtime, tools, testkernel, stub, sapd, keystore-tee, the GUI's target-*), the
#              runtime's and the app's CMake/Gradle build/ dirs and .gradle caches
#   kernel     the hosted kernel build trees: out/kernel*, out/hosted-*, out/prelink*
#   tests      host-test scratch: out/host-tests, out/test*, runtime/target/host-tests-*
#   release    packages and release scratch: out/release, out/package*, out/stage*
#   logs       logs/ and out/session-logs (iOS logs pulled from the phone: keep them while you still need them)
#   images     out/image* (the image sets: rebuilt from inputs/ by scripts/image/build.sh, which takes long)
#   worktrees  git worktrees of this repo whose branch is merged into origin/main and that have no changes
#   all        every category above except images and worktrees
#
# Never touched: inputs/, secrets/, external/, Firmware/, tracked files, and any directory that holds a tracked
# file (tools/oneios-tool/tests/kernelgen/golden/build/ is tracked on purpose). A worktree with uncommitted changes
# is reported, never removed (CLAUDE.md: preserve uncommitted patches).
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$ROOT"

yes=0
cats=()
for arg in "$@"; do
  case $arg in
    --yes|-y) yes=1 ;;
    -h|--help) sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    build|kernel|tests|release|logs|images|worktrees) cats+=("$arg") ;;
    all) cats+=(build kernel tests release logs) ;;
    *) echo "clean.sh: unknown argument '$arg' (./clean.sh --help)" >&2; exit 2 ;;
  esac
done
[ ${#cats[@]} -gt 0 ] || cats=(build)

total=0
# Remove one path if it exists, is inside the checkout, is git-ignored and holds no tracked file.
consider() {
  local p=$1
  [ -e "$p" ] || [ -L "$p" ] || return 0
  case "$p" in
    inputs|inputs/*|secrets|secrets/*|external|external/*|Firmware|Firmware/*|.git|.git/*) return 0 ;;
  esac
  # A path in a submodule (app/) is checked by that submodule's own git.
  local repo=. rel=$p sub
  for sub in $(git config --file .gitmodules --get-regexp '\.path$' 2>/dev/null | awk '{print $2}'); do
    case "$p" in "$sub"/*) repo=$sub; rel=${p#"$sub"/} ;; esac
  done
  if ! git -C "$repo" check-ignore -q -- "$rel"; then
    echo "  skip (not ignored by git): $p"; return 0
  fi
  if [ -n "$(git -C "$repo" ls-files -- "$rel" | head -n 1)" ]; then
    echo "  skip (holds tracked files): $p"; return 0
  fi
  local kb
  if [ -L "$p" ]; then kb=0; else kb=$(du -sk -- "$p" 2>/dev/null | cut -f1); fi
  total=$((total + ${kb:-0}))
  printf '  %8s  %s\n' "$(human "${kb:-0}")" "$p"
  if [ "$yes" = 1 ]; then rm -rf -- "$p"; fi
}
human() {
  local kb=$1
  if [ "$kb" -ge 1048576 ]; then echo "$((kb / 1048576))G"; elif [ "$kb" -ge 1024 ]; then echo "$((kb / 1024))M"; else echo "${kb}K"; fi
}
# Every build-output directory (target, target-*, build, .gradle) under DIRS, not below another one (a build/ inside
# a target/ goes with its target/), outside the never-touched trees.
build_dirs() {
  find "$@" \( -path ./external -o -path ./inputs -o -path ./.git \) -prune -o -type d \
    \( -name target -o -name 'target-*' -o -name build -o -name .gradle \) -prune -print 2>/dev/null |
    sed 's|^\./||' | sort
}
out_glob() {
  local g
  for g in "$@"; do
    # out/ may be a symlink to the main checkout's out/ (a worktree): its entries still count.
    for p in out/$g; do [ -e "$p" ] && echo "$p"; done
  done
}

for cat in "${cats[@]}"; do
  echo "$cat:"
  case $cat in
    build)
      while read -r p; do [ -n "$p" ] && consider "$p"; done < <(build_dirs ./runtime ./tools ./kernel ./userland ./scripts ./app)
      ;;
    kernel) while read -r p; do consider "$p"; done < <(out_glob 'kernel*' 'hosted-*' 'prelink*') ;;
    tests)
      while read -r p; do consider "$p"; done < <(out_glob 'host-tests' 'test*')
      for p in runtime/target/host-tests-*; do [ -e "$p" ] && consider "$p"; done
      ;;
    release) while read -r p; do consider "$p"; done < <(out_glob 'release' 'package*' 'stage*') ;;
    logs) consider logs; while read -r p; do consider "$p"; done < <(out_glob 'session-logs') ;;
    images) while read -r p; do consider "$p"; done < <(out_glob 'image*') ;;
    worktrees)
      git fetch -q origin main 2>/dev/null || echo "  (could not fetch origin/main: using the local copy)"
      git worktree prune
      while read -r wt ref; do
        [ "$wt" = "$ROOT" ] && continue
        [ "$(git -C "$wt" rev-parse --show-toplevel 2>/dev/null)" = "$(git rev-parse --show-toplevel)" ] && continue
        br=${ref#refs/heads/}
        if [ -n "$(git -C "$wt" status --porcelain 2>/dev/null | grep -v '^??' | head -n 1)" ]; then
          echo "  keep (uncommitted changes): $wt [$br]"; continue
        fi
        if ! git merge-base --is-ancestor "$ref" origin/main 2>/dev/null; then
          echo "  keep (not merged into origin/main): $wt [$br]"; continue
        fi
        kb=$(du -sk -- "$wt" 2>/dev/null | cut -f1); total=$((total + ${kb:-0}))
        printf '  %8s  %s [%s, merged]\n' "$(human "${kb:-0}")" "$wt" "$br"
        if [ "$yes" = 1 ]; then git worktree remove "$wt" && git branch -d "$br" >/dev/null; fi
      done < <(git worktree list --porcelain | awk '/^worktree /{w=$2} /^branch /{print w" "$2}')
      ;;
  esac
done
if [ "$yes" = 1 ]; then
  echo "removed $(human "$total")"
else
  echo "would remove $(human "$total") (dry run: ./clean.sh --yes ${cats[*]})"
fi
