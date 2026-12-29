#!/bin/bash
# sapd, Unicorn and the two hook libraries built from a fresh clone of asoft-hosted and from nothing else of ours.
# From outside the clone come only what the repository does not hold: Unicorn 2.1.4's tarball (its project's, by hash),
# hakios's three files at 507298ae, the crates of Cargo.lock (cargo's cache), clang 23, Apple's ld64 for Linux, the
# macOS SDK and the stub set made from the 24A446 dyld cache.
#   clean-sapd.sh            the clone at /root/asoft-hosted-clean
#   clean-sapd.sh same-path  the same clone bind-mounted at the path the shipped build had (private mount namespace)
set -euo pipefail
MODE=${1:-plain}
CL=/root/asoft-hosted-clean
BB=/root/asoft-hosted-clean-build
OLD=/root/oneios-sync-1206/appstore-build
if [ "$MODE" = same-path ] && [ -z "${IN_NS:-}" ]; then
	exec unshare -m --propagation private env IN_NS=1 bash "$0" same-path
fi
if [ "$MODE" = plain ]; then
	rm -rf $CL $BB; git clone -q /root/asoft-hosted $CL; echo "clone: $(git -C $CL rev-parse --short HEAD), $(git -C $CL ls-files | wc -l) files"
fi
SAPD=$CL/sapd; TC=$CL/sapd/toolchain; TGT=$BB/target-ios; UB=$BB/unicorn-ios; US=$BB/unicorn-ios-src; TOOLS=$BB/tools
if [ "$MODE" = same-path ]; then
	# the shipped build's paths: tools/sapd of its worktree, and its build folder
	mkdir -p $BB/ns-sapd $BB/ns-build/ios-tc/scripts $BB/ns-build/ios-tc/tools $BB/ns-build/ios-tc/out
	mount --bind $SAPD /root/oneios-sync-1206/wt-appstore/tools/sapd
	cp -a $OLD/ios-tc/out/ios27-tbd-arm64 $BB/ns-build/ios-tc/out/ 2> /dev/null || true
	mount -t tmpfs -o size=1500m tmpfs $OLD 2> /dev/null || { echo "no tmpfs"; exit 9; }
	mkdir -p $OLD/ios-tc/scripts $OLD/ios-tc/tools $OLD/ios-tc/out $OLD/dl
	cp -a $TC/scripts/ios $OLD/ios-tc/scripts/ios
	cp -a $BB/ns-build/ios-tc/out/ios27-tbd-arm64 $OLD/ios-tc/out/
	cp $BB/dl/unicorn-2.1.4.tar.gz $OLD/dl/
	SAPD=/root/oneios-sync-1206/wt-appstore/tools/sapd; TC=$OLD/ios-tc/scripts; TGT=$OLD/target-ios; UB=$OLD/unicorn-ios; US=$OLD/unicorn-ios-src; TOOLS=$OLD/ios-tc/tools
	TCIOS=$OLD/ios-tc/scripts/ios; STUBS=$OLD/ios-tc/out/ios27-tbd-arm64
else
	mkdir -p $BB/dl; cp $OLD/dl/unicorn-2.1.4.tar.gz $BB/dl/
	TCIOS=$TC/scripts/ios; STUBS=$OLD/ios-tc/out/ios27-tbd-arm64
fi
OUT=$BB/out-$MODE; rm -rf $OUT; mkdir -p $OUT/lib $TOOLS
ln -sfn /usr/bin/clang-23 $TOOLS/clang; ln -sfn /usr/bin/clang++-23 $TOOLS/clang++
export PATH=$HOME/.cargo/bin:$PATH
export IOS_SDK=/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk
export IOS_LD=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin/ld
export IOS_CLANG=$TOOLS/clang
t0=$(date +%s)
# Unicorn
echo "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4  $BB/dl/unicorn-2.1.4.tar.gz" | sha256sum -c - > /dev/null
rm -rf $US $UB; mkdir -p $US; tar -xzf $BB/dl/unicorn-2.1.4.tar.gz -C $US
patch -s -d $US/unicorn-2.1.4 -p1 < $SAPD/patches/unicorn-ios.patch
( export IOS_TBD=$STUBS IOS_MIN=16.5 IOS_TARGET=arm64-apple-ios16.5
  cmake -S $US/unicorn-2.1.4 -B $UB -G Ninja -DCMAKE_AR=/usr/bin/llvm-ar -DCMAKE_RANLIB=/usr/bin/llvm-ranlib \
    -DCMAKE_INSTALL_NAME_TOOL=/usr/bin/llvm-install-name-tool -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
    -DUNICORN_ARCH=x86 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF -DCMAKE_SYSTEM_NAME=Darwin \
    -DCMAKE_SYSTEM_PROCESSOR=arm64 -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_SYSROOT=$IOS_SDK \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=16.5 -DCMAKE_C_COMPILER=$TCIOS/ios-clang -DCMAKE_CXX_COMPILER=$TCIOS/ios-clang++ > $OUT/cmake.log 2>&1
  cmake --build $UB --parallel 6 > $OUT/unicorn.log 2>&1 ) || { tail -20 $OUT/unicorn.log $OUT/cmake.log; exit 2; }
echo "unicorn: $(sha256sum $UB/libunicorn.a | cut -c1-16) $(stat -c %s $UB/libunicorn.a) bytes, $(( $(date +%s) - t0 )) s"
# sapd
( export IOS_TBD=$STUBS IOS_MIN=16.5 IOS_TARGET=arm64-apple-ios16.5
  export CC_aarch64_apple_ios=$TCIOS/ios-clang CARGO_TARGET_AARCH64_APPLE_IOS_LINKER=$TCIOS/ios-clang
  export SAPD_UNICORN_LIB=$UB/libunicorn.a SDKROOT=$IOS_SDK IPHONEOS_DEPLOYMENT_TARGET=16.5 CARGO_TARGET_DIR=$TGT
  cd $SAPD && cargo build --release --locked --offline --target aarch64-apple-ios -j6 > $OUT/cargo.log 2>&1 ) || { tail -25 $OUT/cargo.log; exit 3; }
cp $TGT/aarch64-apple-ios/release/sapd $OUT/sapd-ios
IOS_CCTOOLS=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin python3 -I $TCIOS/ios-sign.py --identifier sapd --entitlements $SAPD/sapd-ent.plist $OUT/sapd-ios > /dev/null
# hook libraries: hakios's files at 507298ae + this repository's three patches
H=$BB/hakios-$MODE; rm -rf $H; mkdir -p $H
cp /root/asoft-hosted-stage/hakios-507298ae/inject_mescal.m /root/asoft-hosted-stage/hakios-507298ae/inject_store.c /root/asoft-hosted-stage/hakios-507298ae/absinthe_bag.h $H/
for p in inject_store-conf-path inject_mescal-report-late-ams inject_mescal-kernel-say; do patch -s -d $H -p1 < $CL/sapd/asoft/hooks/$p.patch; done
( export IOS_TBD=/root/oneios-sync-metal-1206/build/out/ios27-tbd
  $TCIOS/ios-clang -dynamiclib -install_name /private/var/oneios/sapd/lib/libhakios-mescal.dylib -fobjc-arc -framework Foundation $H/inject_mescal.m -o $OUT/lib/libhakios-mescal.dylib
  $TCIOS/ios-clang -dynamiclib -install_name /private/var/oneios/sapd/lib/libhakios-store.dylib -framework Foundation -framework CoreFoundation $H/inject_store.c -o $OUT/lib/libhakios-store.dylib ) > $OUT/hooks.log 2>&1
for l in mescal store; do IOS_CCTOOLS=/root/asoft-macos/oneios/out/ios-toolchain/cctools/bin python3 -I $TCIOS/ios-sign.py --identifier libhakios-$l $OUT/lib/libhakios-$l.dylib > /dev/null; done
echo "total $(( $(date +%s) - t0 )) s"
cmpf() { got=$(sha256sum $1 | cut -c1-64); [ "$got" = "$2" ] && echo "SAME      $(basename $1) $2" || echo "DIFFERENT $(basename $1) built ${got:0:16} shipped ${2:0:16} ($(stat -c %s $1) bytes)"; }
cmpf $OUT/sapd-ios 5dea3571a377b3ace019f2727deab56c0c652b10e252513ebf3da5a31e3d532e
cmpf $OUT/lib/libhakios-mescal.dylib ad910b377a0eb2eac9d76d95f621cafa881fa375af97b91727e50c8a0287fb62
cmpf $OUT/lib/libhakios-store.dylib 8378db9bd036018172166918153600cf93485f8699fd5e834d4ef3f66854e51e
du -sh $BB | cut -f1
