#!/bin/bash
# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Builds asoft-gpu-host in a scratch copy on the WSL disk (the sources live on D:, which is slow and
# nearly full).  Usage:  ./build.sh host|android|aarch64-gnu|test
#   M2V      the patched metal2vulkan working copy   (default /root/build-mali27/src-6122521/metal2vulkan, iDroid 6122521)
#   WORK     scratch directory                       (default /root/build-mali27/ws2)
# `m2v` (the dependency path of Cargo.toml) is a link to $M2V in the scratch copy.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
M2V=${M2V:-/root/build-mali27/src-6122521/metal2vulkan}
WORK=${WORK:-/root/build-mali27/ws2}
NDK=${ANDROID_NDK:-/root/android-build/ndk}
export PATH=$HOME/.cargo/bin:$PATH
mode=${1:-host}

mkdir -p "$WORK/asoft-gpu-host"
rsync -a --delete --exclude target --exclude m2v --exclude Cargo.lock "$here"/ "$WORK/asoft-gpu-host/"
cd "$WORK/asoft-gpu-host"
ln -sfn "$M2V" m2v
# The same dependency versions as the runtime's own workspace.
[ -f Cargo.lock ] || cp "$M2V/Cargo.lock" Cargo.lock
export CARGO_TARGET_DIR=$WORK/target
# The crash report (src/crash.rs) follows the frame pointers.
export RUSTFLAGS="${RUSTFLAGS:-} -C force-frame-pointers=yes"

# The floor tables are generated from the working copy's floor.rs; a drift fails the build.
python3 tools/gen-floor-tables.py "$M2V/crates/metal2vulkan-runtime/src/floor.rs" > "$WORK/floor_tables.rs.new"
if ! cmp -s "$WORK/floor_tables.rs.new" src/floor_tables.rs; then
    echo "build.sh: src/floor_tables.rs is not what tools/gen-floor-tables.py makes of this floor.rs" >&2
    echo "          (cp $WORK/floor_tables.rs.new into $here/src/floor_tables.rs after looking at the diff)" >&2
    diff <(cat src/floor_tables.rs) "$WORK/floor_tables.rs.new" | head -20 >&2 || true
    exit 1
fi

NDK_BIN=$(echo "$NDK"/toolchains/llvm/prebuilt/*/bin)
case $mode in
host)
    cargo build --release
    echo "built $CARGO_TARGET_DIR/release/asoft-gpu-host"
    ;;
test)
    cargo test --release 2>&1
    ;;
android)
    export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$NDK_BIN/aarch64-linux-android30-clang
    export CC_aarch64_linux_android=$NDK_BIN/aarch64-linux-android30-clang
    export AR_aarch64_linux_android=$NDK_BIN/llvm-ar
    cargo build --release --target aarch64-linux-android
    echo "built $CARGO_TARGET_DIR/aarch64-linux-android/release/asoft-gpu-host"
    ;;
aarch64-gnu)
    export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=aarch64-linux-gnu-gcc
    export CC_aarch64_unknown_linux_gnu=aarch64-linux-gnu-gcc
    cargo build --release --target aarch64-unknown-linux-gnu
    echo "built $CARGO_TARGET_DIR/aarch64-unknown-linux-gnu/release/asoft-gpu-host"
    ;;
*)
    echo "usage: build.sh host|test|android|aarch64-gnu" >&2
    exit 2
    ;;
esac
