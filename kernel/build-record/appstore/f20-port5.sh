set -euo pipefail
K=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
LOWT=/root/asoft-kernel-nopc/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
P=$K/port5; rm -rf $P; cp -r $K/port4 $P; rm -rf $P/u
for f in security/mac_vfs.c security/mac_file.c; do mkdir -p $P/a/$(dirname $f) $P/b/$(dirname $f); cp $LOWT/.cache/xnu-work/$f $P/a/$f; cp $LOWT/.cache/xnu-work/$f $P/b/$f; echo $f >> $P/files.txt; done
sort -u -o $P/files.txt $P/files.txt
cp -r $P/b $P/b4      # = the combined kit's tree (+ the two untouched MAC files), for the 0085 diff
grep -n "^mac_vnode_check_open\|^mac_vnode_check_stat\|^mac_file_check_mmap" $P/b/security/*.c
python3 -I /mnt/d/asoft-android/tmp-rooted-d2/sms-kernel/rename-ours.py source --check $P/b/security/mac_vfs.c $P/b/security/mac_file.c
