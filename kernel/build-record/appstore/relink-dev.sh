#!/bin/bash
# Relink the DEVELOPMENT kernel in my copy (run through in-ns.sh) with the original corecrypto archive and compare.
# Optional env: LINKARCHIVES_FILE (a replacement .linkarchives), OUTNAME (default relink-test)
set -euo pipefail
W=/root/work/oneios/out/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted
T=/root/work/oneios/out/toolchain
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
OUTNAME=${OUTNAME:-relink-test}
export CROSS_CLANG=$T/unixnu/llvm/bin/clang
export ONEIOS_IOS_VERSION=27.0
export RC_ProjectSourceVersion=${RC_ProjectSourceVersion:-12377.121.6}
export UNIXNU_TOOLCHAIN=$T/unixnu
export PATH=$T/unixnu/hostbin:$PATH
cd $O
ls -la $CROSS_CLANG; readlink -f $CROSS_CLANG
LDF=$(cat .LDFLAGS)
LIBS=${LDF##* }          # last token: LD_KERNEL_LIBS (libcc_kext.a)
HEAD=${LDF% *}
ARCHIVES=$(cat ${LINKARCHIVES_FILE:-mach.development.bcm2837.link/mach.development.bcm2837.linkarchives})
OUT=${OUTPATH:-$O/$OUTNAME.unstripped.noctf}
rm -f $OUT
echo "== relinking =="
t0=$(date +%s)
cat > /root/oneios-sync-1206/appstore-kernel/ld-cmd.txt <<EOC
$HEAD -filelist link.filelist lastkerneldataconst.o lastkernelconstructor.o nonlto.o version.o -o $OUT $LIBS $ARCHIVES
EOC
set -x
$HEAD -filelist link.filelist lastkerneldataconst.o lastkernelconstructor.o nonlto.o version.o -o $OUT $LIBS $ARCHIVES
set +x
echo "link done in $(( $(date +%s) - t0 )) s"
ls -la $OUT mach.development.bcm2837.unstripped.noctf
sha256sum $OUT mach.development.bcm2837.unstripped.noctf | cut -c1-24
if [ -z "${NOCMP:-}" ]; then
  cmp $OUT orig-noctf.bak && echo "RELINK = ORIGINAL (byte for byte)" || echo "RELINK DIFFERS"
fi
