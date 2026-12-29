M=/root/oneios-sync-1206/appstore-kernel
KS=/root/oneios-sync-kernel-1206
NOPC=/root/asoft-kernel-nopc
W=/root/work/oneios/out/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted
T=/root/work/oneios/out/toolchain
D=$W/tree/build/native-legacy-display
DLOW=$NOPC/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/native-legacy-display
export UNIXNU_DEVICE=/root/work/oneios/out/hosted-device-pc
export CROSS_CLANG=$T/unixnu/llvm/bin/clang
export ONEIOS_IOS_VERSION=27.0
export UNIXNU_TOOLCHAIN=$T/unixnu
export PATH=/usr/lib/llvm-23/bin:$T/unixnu/hostbin:$PATH
export UNIXNU_SDKROOT=$W/tree/.cache/fakeroot
gen_display() { # $1 = tool
	local shims=()
	for s in xcrun plutil codesign csh; do shims+=(--ro-bind "$T/unixnu/usrbin/$s" "/usr/bin/$s"); done
	( cd "$W/tree" && bwrap --dev-bind / / --overlay-src /usr/bin --tmp-overlay /usr/bin "${shims[@]}" -- "$1" kernel gen display )
}
