#!/bin/bash
# Combined kit (App Store r3 + SMS banner): sources of every object that changes or carries our names.
#   port4/a  = the build's sources
#   port4/u  = a + hosted 0077-0080 (kit 8b7c683a) + ours 0081-0083      (unrenamed: compile control = 8b7c683a/build/r3 objects)
#   port4/b  = u renamed with rename-ours.py source, + 0084 (SMS, asoft-named, renumbered from the rooted line's 0082)
set -euo pipefail
K=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
LOWT=/root/asoft-kernel-nopc/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
REN=/mnt/d/asoft-android/tmp-rooted-d2/sms-kernel/rename-ours.py
K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a
P=$K/port4; rm -rf $P; mkdir -p $P/a
# files 0070-0074 touched (in the build's tree already) + ours + 0077-0080's
F70=$(cd /root/oneios-sms-kernel/src && for p in 0070 0071 0072 0073 0074; do git show c3aa041:$(git ls-tree --name-only c3aa041 kernel/patches/oneios-hosted/ | grep "/$p-") | grep '^+++ b/' | cut -c7- | awk '{print $1}'; done | sort -u)
FILES=$(printf '%s\n' $F70 bsd/kern/kern_exec.c security/mac_base.c bsd/kern/kern_descrip.c bsd/kern/kern_mman.c \
  osfmk/vm/vm_map.c osfmk/arm64/hosted/hosted_user.c bsd/kern/kern_sysctl.c iokit/Kernel/IOPMrootDomain.cpp | sort -u)
echo "$FILES" > $P/files.txt
for f in $FILES; do mkdir -p $P/a/$(dirname $f); cp $LOWT/.cache/xnu-work/$f $P/a/$f; done
cp -r $P/a $P/u
for f in $K6/hosted-patches/00*.patch $K/patches3/008[123]-*.patch; do echo "== $(basename $f)"; grep -v '^#' $f | patch -p1 -d $P/u --no-backup-if-mismatch -s; done
cp -r $P/u $P/b
for f in $FILES; do printf '%-45s old names %s\n' $f "$(python3 -I $REN source --check $P/b/$f | awk '{print $1}')"; done
for f in $FILES; do python3 -I $REN source $P/b/$f > /dev/null; done
grep -v '^#' $K/patches4-0084.tmp | patch -p1 -d $P/b --no-backup-if-mismatch
left=0; for f in $FILES; do n=$(python3 -I $REN source --check $P/b/$f | awk '{print $1}'); [ "$n" = 0 ] || { echo "LEFT $n in $f"; left=1; }; done; echo "names left: $left"
cd $P; diff -rq u b | sed 's#^#changed by rename/0084: #'
grep -rn "oneios-[a-z-]*" -o b | sed 's/.*://' | sort | uniq -c
