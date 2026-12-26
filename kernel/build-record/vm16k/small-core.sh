#!/bin/bash
# small-core.sh : inside ns16.sh's private overlay of the PC build tree. Compiles the six objects 0182 changes, for the watch (k16) and iOS 16 (k11-fix)
# kernels: "ctl" = the sources as they are (must equal the objects of the shipped kernels), "new" = with 0182. Then links both of each.
set -euo pipefail
S=/mnt/c/asoft-runs/native-speed/guests16k/s; G=/root/ns-g16k; P=$S/../0182-asoft-vm-16k.patch
. /root/asoft-watch/scripts/genenv.inc
X=$W/tree/.cache/xnu-work; O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
SRCS="bsd/kern/mach_loader.c osfmk/arm/arm_init.c osfmk/arm/commpage/commpage.c osfmk/vm/vm_shared_region.c osfmk/arm/pmap/pmap.c"
HU=osfmk/arm64/hosted/hosted_user.c
C=/root/wt/scan10-watch-k16/kernel/build-record/0132/compile15.py
mkdir -p $G/objs $G/src; rm -rf $G/objs/* $G/src/*
for f in $SRCS osfmk/arm64/hosted/hosted_pmap.h $HU; do mkdir -p $G/src/base/$(dirname $f); cp $X/$f $G/src/base/$f; done
for f in osfmk/arm/pmap/pmap.c osfmk/arm64/hosted/hosted_pmap.h bsd/kern/mach_loader.c; do cmp $X/$f /root/asoft-vision/k17/src-ctl/$f || echo "NOTE $f differs from the visionOS control source"; done
hu() { case $1 in watch) echo /root/asoft-vision/k17/src-ctl/$HU;; ios16) echo /root/work/i16derive/src/b/$HU;; esac; }
echo "--- controls (k16 / k11-fix objects)"
for g in watch ios16; do cp $(hu $g) $X/$HU; python3 -I $C $O $G/objs/ctl-$g $HU; done
python3 -I $C $O $G/objs/ctl $SRCS
for o in bsd/DEVELOPMENT/mach_loader.o osfmk/DEVELOPMENT/{arm_init,commpage,vm_shared_region,pmap}.o; do
  cmp -s $G/objs/ctl/$o /root/work/oneios/out/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/$o && echo "same-in-overlay $o"
  echo "vision core-ctl $o $(sha256sum /root/asoft-vision/k17/core-ctl/$o | cut -c1-16)"; done
echo "--- with 0182"
for g in watch ios16; do
  cp $(hu $g) $X/$HU; for f in $SRCS osfmk/arm64/hosted/hosted_pmap.h; do cp $G/src/base/$f $X/$f; done; rm -f $X/osfmk/arm64/hosted/fill_run.h
  patch -p1 -d $X --no-backup-if-mismatch < $P | grep -vE '^patching file' || true
  python3 -I $C $O $G/objs/new-$g $SRCS $HU
  for f in $SRCS osfmk/arm64/hosted/hosted_pmap.h osfmk/arm64/hosted/fill_run.h $HU; do mkdir -p $G/src/new-$g/$(dirname $f); cp $X/$f $G/src/new-$g/$f; done
done
echo "vision core-new:"; (cd /root/asoft-vision/k17/core-new && find . -name '*.o' | xargs sha256sum | cut -c1-16,65-)
