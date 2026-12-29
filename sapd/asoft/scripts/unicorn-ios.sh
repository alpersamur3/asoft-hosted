#!/bin/bash
# Unicorn 2.1.4 + tools/sapd/patches/unicorn-ios.patch as a static arm64 iOS library (upstream build_sapd.rs ios_unicorn's
# cmake line; the compiler wrappers are my toolchain folder's ios-clang with the plain arm64 target and stubs).
set -euo pipefail
B=/root/oneios-sync-1206/appstore-build
WT=/root/oneios-sync-1206/wt-appstore
TC=$B/ios-tc
export IOS_SDK=/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk
export IOS_LD=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld
export IOS_TBD=$TC/out/ios27-tbd-arm64
export IOS_MIN=16.5 IOS_TARGET=arm64-apple-ios16.5 IOS_CLANG=/root/oneios-sync-1206/appstore-build/ios-tc/tools/clang
echo "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4  $B/dl/unicorn-2.1.4.tar.gz" | sha256sum -c -
rm -rf $B/unicorn-ios-src $B/unicorn-ios; mkdir -p $B/unicorn-ios-src
tar -xzf $B/dl/unicorn-2.1.4.tar.gz -C $B/unicorn-ios-src
SRC=$B/unicorn-ios-src/unicorn-2.1.4
patch -d $SRC -p1 < $WT/tools/sapd/patches/unicorn-ios.patch
cmake -S $SRC -B $B/unicorn-ios -G Ninja -DCMAKE_AR=/usr/bin/llvm-ar -DCMAKE_RANLIB=/usr/bin/llvm-ranlib \
  -DCMAKE_INSTALL_NAME_TOOL=/usr/bin/llvm-install-name-tool -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DUNICORN_ARCH=x86 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF -DCMAKE_SYSTEM_NAME=Darwin \
  -DCMAKE_SYSTEM_PROCESSOR=arm64 -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_SYSROOT=$IOS_SDK \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=16.5 -DCMAKE_C_COMPILER=$TC/scripts/ios/ios-clang -DCMAKE_CXX_COMPILER=$TC/scripts/ios/ios-clang++ 2>&1 | tail -15
cmake --build $B/unicorn-ios --parallel 6 2>&1 | tail -15
ls -la $B/unicorn-ios/libunicorn.a && sha256sum $B/unicorn-ios/libunicorn.a
grep -E 'HAVE_PTHREAD_JIT|CONFIG_DARWIN|HOST_AARCH64|CONFIG_POSIX' -r $B/unicorn-ios --include=config-host.h | head
