#!/bin/bash
# My iOS user-space toolchain folder: copies of the Metal session's scripts/ios (read from its tree), and a small stub set
# for plain arm64 links: the 24A446 stubs it made say "arm64e-ios" only (the cache is arm64e); an arm64 process on this
# iOS loads the same libraries, so the copies here name both targets. Nothing of the Metal session's tree is written.
set -euo pipefail
B=/root/oneios-sync-1206/appstore-build
SRC=/root/oneios-sync-metal-1206/build
TC=$B/ios-tc
rm -rf $TC; mkdir -p $TC/scripts $TC/out
cp -a $SRC/scripts/ios $TC/scripts/ios
A=$TC/out/ios27-tbd-arm64; mkdir -p $A/usr/lib $A/System/Library/Frameworks
T=$SRC/out/ios27-tbd
cp -a $T/usr/lib/system $A/usr/lib/
for f in libSystem.B.tbd libSystem.tbd libiconv.2.tbd libiconv.tbd libresolv.9.tbd libresolv.tbd libobjc.A.tbd libobjc.tbd libc++.1.tbd libc++.tbd libc++abi.tbd libcharset.1.tbd libz.1.tbd libz.tbd; do
  [ -e $T/usr/lib/$f ] && cp -a $T/usr/lib/$f $A/usr/lib/ || echo "no stub $f"
done
for fw in CoreFoundation Foundation Security SystemConfiguration CFNetwork; do cp -a $T/System/Library/Frameworks/$fw.framework $A/System/Library/Frameworks/; done
find $A -name '*.tbd' -type f -print0 | xargs -0 sed -i 's/arm64e-ios/arm64-ios, arm64e-ios/g'
find $A -name '*.tbd' | wc -l; du -sh $A; head -3 $A/usr/lib/libSystem.B.tbd
export PATH=$HOME/.cargo/bin:$PATH
rustup target add aarch64-apple-ios 2>&1 | tail -3
rustup target list --installed | tr '\n' ' '; du -sh ~/.rustup/toolchains/1.98.1-x86_64-unknown-linux-gnu/lib/rustlib/aarch64-apple-ios
df -h / /mnt/d | tail -2
