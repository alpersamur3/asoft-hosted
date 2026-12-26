#!/bin/bash
# cf-core.sh : inside ns16.sh's private overlay. The same six objects with 0182 and 0190 (the cache file's kernel half), for the watch and iOS 16 kernels.
# hostcall.h of this build tree is older than the shipped balloon (0171): its host-call slot (ram_target) goes in first, so that 0190's two slots land where the engine has them.
set -euo pipefail
S=/mnt/c/asoft-runs/native-speed/guests16k; G=/root/ns-g16k/cf
. /root/asoft-watch/scripts/genenv.inc
X=$W/tree/.cache/xnu-work; O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
SRCS="bsd/kern/mach_loader.c osfmk/arm/arm_init.c osfmk/arm/commpage/commpage.c osfmk/vm/vm_shared_region.c osfmk/arm/pmap/pmap.c"
HU=osfmk/arm64/hosted/hosted_user.c; H="osfmk/arm64/hosted/hosted_pmap.h osfmk/arm64/hosted/hostcall.h osfmk/arm64/hosted/hosted.h osfmk/arm/pmap/pmap.h"
C=/root/wt/scan10-watch-k16/kernel/build-record/0132/compile15.py
rm -rf $G/objs $G/src; mkdir -p $G/objs $G/src/base
for f in $SRCS $H; do mkdir -p $G/src/base/$(dirname $f); cp $X/$f $G/src/base/$f; done
python3 -I - $G/hc0171.patch <<'P'
import sys
s=open('/root/wt/watch-vm16k/kernel/asoft-patches/0171-balloon.patch').read()
i=s.index('--- a/osfmk/arm64/hosted/hostcall.h'); j=s.find('--- a/',i+5); open(sys.argv[1],'w').write(s[i:j if j>0 else None])
P
for g in watch ios16; do
  case $g in watch) cp /root/asoft-vision/k17/src-ctl/$HU $X/$HU;; ios16) cp /root/work/i16derive/src/b/$HU $X/$HU;; esac
  for f in $SRCS $H; do cp $G/src/base/$f $X/$f; done; rm -f $X/osfmk/arm64/hosted/fill_run.h
  for p in $G/hc0171.patch $S/0182-asoft-vm-16k.patch $S/0190-asoft-cache-file.patch; do patch -p1 -d $X --no-backup-if-mismatch < $p | grep -vE '^patching file' || true; done
  if find $X/osfmk $X/bsd -newer $G/hc0171.patch -name '*.rej' | grep .; then echo "REJECTED"; exit 3; fi
  python3 -I - $X/osfmk/arm64/hosted/hostcall.h /root/wt/eng-16k-020/runtime/xnuhost/include/xnuhost/hostcall.h <<'P'
import re,sys
def slots(p): s=open(p).read(); s=s[s.index('struct xh_vector {'):]; return re.findall(r'\(\*(\w+)\)\(', s[:s.index('\n};')])
a,b=slots(sys.argv[1]),slots(sys.argv[2]); print('host-call slots: kernel %d, engine %d, %s'%(len(a),len(b),'same order' if a==b else 'DIFFERENT')); sys.exit(a!=b)
P
  python3 -I $C $O $G/objs/$g $SRCS $HU
  for f in $SRCS $H osfmk/arm64/hosted/fill_run.h $HU; do mkdir -p $G/src/$g/$(dirname $f); cp $X/$f $G/src/$g/$f; done
done
