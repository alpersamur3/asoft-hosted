#!/bin/bash
# The objects of the appstore line (kit 5a1b537e's core9-b, deleted with /root/oneios-sync-1206) again: the PC build's sources
# (0001-0076, old names) renamed to our names (rename-ours.py), then 0077-0089 of kernel/asoft-patches applied, compiled from their
# compile records. Each object is compared with the hash k14's link recorded (need.txt). Run through ns15.sh.
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
set -euo pipefail
WT=${1:-/root/wt/watch-hosted-k13}
OUTD=${2:-/root/asoft-watch/core15}
. /root/asoft-watch/scripts/genenv.inc
X=$W/tree/.cache/xnu-work
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
REN=/mnt/d/asoft-android/tmp-rooted-d2/sms-kernel/rename-ours.py
TARGETS="osfmk/vm/vm_map.c osfmk/arm64/hosted/hosted_user.c bsd/kern/kern_sysctl.c iokit/Kernel/IOPMrootDomain.cpp bsd/dev/arm/systemcalls.c bsd/kern/kern_mib.c bsd/vfs/vfs_syscalls.c bsd/vfs/vfs_vnops.c iokit/Kernel/IORegistryEntry.cpp iokit/Kernel/IOUserClient.cpp libkern/crypto/corecrypto_aes.c bsd/kern/kern_descrip.c security/mac_vfs.c security/mac_file.c bsd/kern/kern_exit.c"
PATCHED=$(for p in $WT/kernel/asoft-patches/00[78]*.patch; do grep '^+++ ' $p | awk '{print $2}' | sed 's#^b/##'; done | sort -u)
for f in $TARGETS $PATCHED; do [ -f $X/$f ] && python3 -I $REN source $X/$f > /dev/null; done
for p in 0077 0078 0079 0080 0081 0082 0083 0084 0085 0086 0087 0088 0089; do
	f=$(ls $WT/kernel/asoft-patches/$p-*.patch)
	grep -v '^#' $f | patch -p1 -d $X --no-backup-if-mismatch -s && echo "applied $(basename $f)"
done
rm -rf $OUTD; mkdir -p $OUTD
python3 -I $HERE/compile15.py $O $OUTD $TARGETS | tee $OUTD/objs.txt
echo "--- against k14's link (need.txt)"
while read h o; do
	got=$(grep -E "^obj +$o " $OUTD/objs.txt | awk "{print \$3}" || true)
	[ -n "$got" ] || continue
	[ "$got" = "$h" ] && echo "SAME   $o $h" || echo "DIFFER $o got $got want $h"
done < $HERE/need.txt
