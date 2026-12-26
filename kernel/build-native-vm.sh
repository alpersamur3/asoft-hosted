#!/bin/bash
# Build the non-hosted, native-EL1 virtio OneiOS XNU kernel (xnu-12377.121.6, arm64e with PAC,
# iOS 27 / iPhone18,2 profile, KERNEL_DEFCONFIG=oneios_defconfig, WITHOUT CONFIG_XNU_HOSTED=y)
# for unlocked Android hosts running KVM (/dev/kvm, primary generic path) or Gunyah (/dev/gunyah,
# Qualcomm/Samsung unlocked workaround).
#
#   scripts/bg.sh kernel-native-vm kernel/build-native-vm.sh
#   kernel/build-native-vm.sh --check          # dry-run preflight (no compile, no downloads)
#   kernel/build-native-vm.sh --help
#
# Env:
#   KERNEL_OUT=...        isolated output root (default $ROOT/out/kernel-native-vm; never clobbers
#                         out/kernel or out/kernel-hosted*)
#   KERNEL_DEFCONFIG=...  defconfig in kernel/device/configs/ (default oneios_defconfig; refused if
#                         CONFIG_XNU_HOSTED=y is set)
#   STAGE=prepare|build   sources/tree only, or full kernel build (default build)
#   CLEAN=1               remove the build tree first
#   JOBS=N                parallelism
#   XNU_LINUX_PREFIX=...  xnu-linux-toolchain prefix on Linux (default $ROOT/out/toolchain)
#
# Output: $KERNEL_OUT/builds/<build id>/ (xnu.macho, xnu.macho.build.json, series.txt), linked as
# $KERNEL_OUT/current. Never modifies kernel/build-hosted.sh or oneios_hosted_defconfig.
# Status: host-tested only — not yet booted on a phone (see docs/gunyah.md).
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
die() { echo "build-native-vm: $*" >&2; exit 1; }

usage() {
  cat <<'EOF'
usage: kernel/build-native-vm.sh [--check] [--help]

Build the non-hosted, native-EL1 virtio OneiOS XNU kernel (KERNEL_DEFCONFIG=oneios_defconfig,
WITHOUT CONFIG_XNU_HOSTED=y) for unlocked Android hosts using /dev/kvm (primary) or /dev/gunyah
(Qualcomm/Samsung workaround).

Options:
  --check   Dry-run preflight: check host tools, verify oneios_defconfig has no CONFIG_XNU_HOSTED=y,
            verify isolated KERNEL_OUT, and report external/UniXNU-droidvm Gunyah vCPU compat patch
            availability without modifying any files or starting a build.
  --help    Show this help message and exit 0.

Environment:
  KERNEL_OUT        Output directory (default: out/kernel-native-vm; isolated from out/kernel and
                    out/kernel-hosted* so hosted Galaxy S24 Ultra builds are never clobbered).
  KERNEL_DEFCONFIG  Defconfig name under kernel/device/configs/ (default: oneios_defconfig).
  STAGE             prepare | build (default: build).
  CLEAN             1 to remove the UniXNU build tree before building.
  JOBS              Parallel build jobs.
EOF
}

check_only=0
while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0 ;;
    --check) check_only=1 ;;
    *) die "unknown option '$1' (try --help)" ;;
  esac
  shift
done

CONFIG_NAME=${KERNEL_DEFCONFIG:-oneios_defconfig}
DEFCONFIG_PATH=$ROOT/kernel/device/configs/$CONFIG_NAME
OUT_DIR=${KERNEL_OUT:-$ROOT/out/kernel-native-vm}
HOST=$(uname -s)

# 1. Verify defconfig exists and is strictly non-hosted (no CONFIG_XNU_HOSTED=y).
[ -f "$DEFCONFIG_PATH" ] || die "defconfig not found: $DEFCONFIG_PATH"
if grep -Eq '^[[:space:]]*CONFIG_XNU_HOSTED=y([[:space:]]|#|$)' "$DEFCONFIG_PATH"; then
  die "$DEFCONFIG_PATH enables CONFIG_XNU_HOSTED=y; native VM builds require a non-hosted defconfig (oneios_defconfig)"
fi

# 2. Verify KERNEL_OUT stays isolated from default out/kernel and hosted trees.
case "$OUT_DIR" in
  "$ROOT/out/kernel"|"$ROOT/out/kernel/"|"$ROOT/out/kernel-hosted"|"$ROOT/out/kernel-hosted-"*)
    die "KERNEL_OUT=$OUT_DIR overlaps the default or hosted kernel output tree; use an isolated path (default: $ROOT/out/kernel-native-vm)" ;;
esac

# 3. Check host tools.
missing=()
case "$HOST" in
  Linux)
    # python3 is only for other projects' pinned scripts run by UniXNU/xnu-linux-toolchain (build-linux.sh).
    for t in clang git make cmake ninja python3 flex bison m4 dsymutil; do
      command -v "$t" >/dev/null 2>&1 || command -v "llvm-$t" >/dev/null 2>&1 || missing+=("$t")
    done
    if ! command -v cargo >/dev/null 2>&1 && [ ! -x "$HOME/.cargo/bin/cargo" ]; then
      missing+=("cargo")
    fi
    ;;
  Darwin)
    for t in clang git xcodebuild; do
      command -v "$t" >/dev/null 2>&1 || missing+=("$t")
    done
    if ! command -v cargo >/dev/null 2>&1 && [ ! -x "$HOME/.cargo/bin/cargo" ]; then
      missing+=("cargo")
    fi
    ;;
  *)
    die "unsupported host OS '$HOST' (Linux or macOS only)" ;;
esac

if [ ${#missing[@]} -ne 0 ]; then
  die "missing host tool(s): ${missing[*]}"
fi

# 4. Report external/UniXNU-droidvm Gunyah vCPU compatibility patch availability (Snapdragon workaround).
report_gunyah_compat() {
  local droidvm=$ROOT/external/UniXNU-droidvm found
  if [ ! -d "$droidvm" ]; then
    echo "build-native-vm: gunyah-compat: external/UniXNU-droidvm not fetched yet (run kernel/fetch.sh; only needed for Snapdragon /dev/gunyah workarounds, not /dev/kvm)"
    return 0
  fi
  found=$(find "$droidvm" -maxdepth 4 -type f \( -iname '*gunyah*' -o -iname '*vcpu*' \) 2>/dev/null | sort || true)
  if [ -n "$found" ]; then
    echo "build-native-vm: gunyah-compat: found in external/UniXNU-droidvm:"
    while IFS= read -r line; do
      [ -z "$line" ] || echo "  - ${line#"$ROOT"/}"
    done <<< "$found"
  else
    echo "build-native-vm: gunyah-compat: external/UniXNU-droidvm present at checkout, no dedicated Gunyah vCPU compat patch files found (standard virtio/KVM path unaffected; check Snapdragon Gunyah vCPU quirks if targeting /dev/gunyah)"
  fi
}

if [ "$check_only" = 1 ]; then
  echo "build-native-vm: host=$HOST tools=ok"
  echo "build-native-vm: defconfig=$CONFIG_NAME (verified: no CONFIG_XNU_HOSTED=y)"
  echo "build-native-vm: out=$OUT_DIR (isolated from out/kernel and out/kernel-hosted*)"
  if [ "$HOST" = Linux ]; then
    if [ -x /usr/bin/xcrun ] && [ -x /usr/bin/plutil ] && [ -x /usr/bin/codesign ] && [ -x /bin/csh ]; then
      echo "build-native-vm: linux-shims: installed in /usr/bin"
    elif command -v bwrap >/dev/null 2>&1; then
      echo "build-native-vm: linux-shims: bubblewrap (bwrap) available for temporary /usr/bin overlay"
    else
      echo "build-native-vm: linux-shims: warning: neither /usr/bin/{xcrun,plutil,codesign,csh} nor bwrap found (install bubblewrap before building)"
    fi
  fi
  report_gunyah_compat
  echo "build-native-vm: preflight ok (native-EL1 virtio XNU; host-tested only — not yet booted on a phone)"
  exit 0
fi

report_gunyah_compat
export KERNEL_DEFCONFIG=$CONFIG_NAME
export KERNEL_OUT=$OUT_DIR
echo "build-native-vm: building native-EL1 virtio XNU (defconfig=$KERNEL_DEFCONFIG, out=$KERNEL_OUT)"
case "$HOST" in
  Linux) exec "$ROOT/kernel/build-linux.sh" ;;
  Darwin) exec "$ROOT/kernel/build-macos.sh" ;;
esac
