#!/bin/bash
# sapd for iOS arm64 (Rust target aarch64-apple-ios, as upstream), linked against the 24A446 stubs, then signed ad hoc
# with tools/sapd/sapd-ent.plist; the two hook libraries (arm64e) from hakios's sources at 507298ae, signed ad hoc.
set -euo pipefail
B=/root/oneios-sync-1206/appstore-build
WT=/root/oneios-sync-1206/wt-appstore
TC=$B/ios-tc
OUT=$B/ios-out; mkdir -p $OUT/lib
export PATH=$HOME/.cargo/bin:$PATH
export IOS_SDK=/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk
export IOS_LD=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld
export IOS_CLANG=/root/oneios-sync-1206/appstore-build/ios-tc/tools/clang
if [ "${1:-all}" != hooks ]; then
( export IOS_TBD=$TC/out/ios27-tbd-arm64 IOS_MIN=16.5 IOS_TARGET=arm64-apple-ios16.5
  export CC_aarch64_apple_ios=$TC/scripts/ios/ios-clang CARGO_TARGET_AARCH64_APPLE_IOS_LINKER=$TC/scripts/ios/ios-clang
  export SAPD_UNICORN_LIB=$B/unicorn-ios/libunicorn.a SDKROOT=$IOS_SDK IPHONEOS_DEPLOYMENT_TARGET=16.5
  export CARGO_TARGET_DIR=$B/target-ios
  cd $WT/tools/sapd && cargo build --release --locked --offline --target aarch64-apple-ios -j6 2>&1 | tail -25 )
cp $B/target-ios/aarch64-apple-ios/release/sapd $OUT/sapd-ios
IOS_CCTOOLS=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin python3 -I $TC/scripts/ios/ios-sign.py --identifier sapd --entitlements $WT/tools/sapd/sapd-ent.plist $OUT/sapd-ios
fi
( export IOS_TBD=/root/oneios-sync-metal-1206/build/out/ios27-tbd
  H=$B/hakios-ours
  $TC/scripts/ios/ios-clang -dynamiclib -install_name /private/var/oneios/sapd/lib/libhakios-mescal.dylib -fobjc-arc -framework Foundation $H/inject_mescal.m -o $OUT/lib/libhakios-mescal.dylib 2>&1 | tail -20
  $TC/scripts/ios/ios-clang -dynamiclib -install_name /private/var/oneios/sapd/lib/libhakios-store.dylib -framework Foundation -framework CoreFoundation $H/inject_store.c -o $OUT/lib/libhakios-store.dylib 2>&1 | tail -20 )
IOS_CCTOOLS=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin python3 -I $TC/scripts/ios/ios-sign.py --identifier libhakios-mescal $OUT/lib/libhakios-mescal.dylib
IOS_CCTOOLS=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin python3 -I $TC/scripts/ios/ios-sign.py --identifier libhakios-store $OUT/lib/libhakios-store.dylib
ls -la $OUT $OUT/lib; sha256sum $OUT/sapd-ios $OUT/lib/*
